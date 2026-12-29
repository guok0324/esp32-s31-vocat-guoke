#include "modules/audio/media_focus.hpp"
/*
 * VoCat S31 NetEase Cloud Music screen (ScreenNetease):
 * - Authentic pitch-black / crimson circular watch UI (360x360, R_safe <= 172)
 * - Swipe-left synchronized LRC lyrics + Notification Center live lyric sync
 * - Hybrid Direct-CDN / Cloud-proxy streaming + transparent SD playback cache
 * - Playlists / Daily Recommend / Liked (ETag SWR) / Voice + Handwriting + Pinyin Search
 * - Unlike confirmation modal (instant Like, guarded Unlike)
 */
#include "netease.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <ctime>
#include <iterator>
#include <numeric>
#include <utility>

#include "cJSON.h"
#include "esp_crt_bundle.h"
#include "esp_heap_caps.h"
#include "esp_http_client.h"
#include "esp_log.h"
#include "esp_random.h"
#include "esp_timer.h"
#include "src/misc/cache/instance/lv_image_cache.h"

#include "brookesia/service_helper.hpp"
#include "modules/ai_agents.hpp"
#include "brookesia/lib_utils/function_guard.hpp"
#include "modules/cloud/cloud_client.hpp"
#include "modules/config/watch_config.hpp"
#include "modules/diag/netease_trace.hpp"
#include "modules/display/display.hpp"
#include "modules/display/ui/ui_theme.hpp"
#include "modules/display/ui/ui_transition.hpp"
#include "modules/display/ui/ui_widgets.hpp"
#include "modules/display/ui/lyric_line.hpp"
#include "modules/general_services.hpp"
#include "modules/media/music_downloader.hpp"
#include "modules/media/music_session.hpp"
#include "modules/media/netease_cache.hpp"
#include "modules/storage/storage_manager.hpp"

using namespace esp_brookesia;
using AudioHelper = service::helper::Audio;
using AudioPlaybackHelper = service::helper::AudioPlayback;
using BtSpeakerHelper = service::helper::BtSpeaker;

extern lv_font_t font_ui_14;
extern lv_font_t font_ui_20;
extern lv_font_t font_icons;
extern lv_font_t font_icons_28;
extern void ai_agents_set_local_music_status(bool playing, bool paused, const std::string &title, const std::string &url);

namespace {

constexpr const char *TAG = "ScreenNetease";
constexpr uint32_t kBg           = 0x141216;
constexpr uint32_t kPlayerBaseColor = 0x201018;
constexpr uint32_t kSurface      = 0x262128;
constexpr uint32_t kSurfHi       = 0x372B33;
constexpr uint32_t kBorder       = 0x51313A;
constexpr uint32_t kPlayingRow   = 0x391E27;
constexpr uint32_t kNeRed        = 0xE60026;
constexpr uint32_t kNeRedPress   = 0xBC0020;
constexpr uint32_t kNeCrimson    = 0xFF546D;
constexpr uint32_t kNeGold       = 0xF59E0B;
constexpr uint32_t kNeGreen      = 0x22C55E;
constexpr uint32_t kText         = 0xFFFFFF;
constexpr uint32_t kSub          = 0xBCB1B1;
constexpr uint32_t kDim          = 0xA49498;
constexpr uint32_t kLyricNear    = 0xAAA0A9;
constexpr uint32_t kTrackBg      = 0x26262E;

constexpr size_t kMaxHttpJsonBytes = 32768;
constexpr int kLikedRows = 10;
constexpr int kLikedFetchCount = 20;
constexpr int kLyricPitch = 38;
constexpr int kLyricViewport = 176;
constexpr int kLyricTextWidth = 252;
constexpr int kHeartW = 24;
constexpr int kHeartH = 24;

enum class BtnAct : uintptr_t {
    TabPlaylist = 0,
    TabSearch,
    TabOffline,
    TabDownloads,
    OfflineDownloads,
    OfflineExternal,
    TabAccount,
    OpenPlayer,
    OpenMenu,
    OpenLyrics,
    StartQr,
    Back,
    Prev,
    PlayPause,
    Next,
    ToggleLike,
    ConfirmUnlike,
    CancelUnlike,
    VolOpen,
    VolClose,
    MoreOpen,
    MoreClose,
    MoreDl,
    MoreMode,
    OpenQueue,
    SongNext,
    SongDownload,
    SongActionsClose,
    OpenBind,
    RefreshStatus,
    SrcLiked,
    SrcDaily,
    SrcPlaylists,
    RefreshList,
    BackPlaylists,
    LoadMoreLiked,
    PrevLiked,
    LoadMorePl,
    RefreshLocal,
    ClearCache,
    OpenHwSearch,
    OpenPinyinSearch,
    StartVoiceTap,
    ShowLogout,
    CloseLogout,
    DoLogout,
    BindCloseOffline,
    BindOpenCloud,
    OpenLiked,
    OpenDaily,
    OpenPlaylists,
    OpenCharts,
    OpenRecent,
    OpenProfile,
    DoClearCache,
    ToggleQuality,
    CacheQuality,
    UpgradeAll,
    QualityPrev,
    QualityNext,
};

inline lv_color_t col(uint32_t hex) { return lv_color_hex(hex); }

constexpr uint16_t pack_rgb565(uint8_t r, uint8_t g, uint8_t b)
{
    return static_cast<uint16_t>(((r & 0xF8) << 8) | ((g & 0xFC) << 3) | (b >> 3));
}

constexpr int kPlayerEdge = round_ui::kScreenSize;
constexpr int kRimRed = (kPlayerBaseColor >> 16) & 0xff;
constexpr int kRimGreen = (kPlayerBaseColor >> 8) & 0xff;
constexpr int kRimBlue = kPlayerBaseColor & 0xff;

const lv_image_dsc_t *ensure_player_background()
{
    static uint16_t *s_pixels = nullptr;
    static lv_image_dsc_t s_dsc{};
    if (s_pixels) return &s_dsc;

    constexpr size_t kBytes = static_cast<size_t>(kPlayerEdge) * kPlayerEdge * sizeof(uint16_t);
    auto *pixels = static_cast<uint16_t *>(heap_caps_aligned_alloc(64, kBytes, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
    if (!pixels) return nullptr;

    // Bake the exact same Bayer-dithered wine-red circular glow once into PSRAM (reclaims 253 KiB Flash).
    static constexpr uint8_t bayer[4][4] = {{0, 8, 2, 10}, {12, 4, 14, 6}, {3, 11, 1, 9}, {15, 7, 13, 5}};
    constexpr int radius_sq = kPlayerEdge * kPlayerEdge;
    for (int y = 0; y < kPlayerEdge; ++y) {
        const int dy = 2 * y + 1 - kPlayerEdge;
        const int light_y = dy + 104;
        uint16_t *row = pixels + y * kPlayerEdge;
        for (int x = 0; x < kPlayerEdge; ++x) {
            const int dx = 2 * x + 1 - kPlayerEdge;
            const int edge_sq = radius_sq - dx * dx - dy * dy;
            if (edge_sq <= 0) {
                row[x] = 0;
                continue;
            }
            const int glow_sq = radius_sq - dx * dx - light_y * light_y * 2;
            const int light = std::min(std::max(0, 96 * glow_sq / radius_sq), 192 * edge_sq / radius_sq);
            const int noise = light > 0 ? bayer[y & 3][x & 3] : 0;
            row[x] = pack_rgb565(
                kRimRed + light / 3 + noise / 2,
                kRimGreen + light / 12 + noise / 4,
                kRimBlue + light / 10 + noise / 2);
        }
    }
    s_pixels = pixels;
    s_dsc = {};
    s_dsc.header.magic = LV_IMAGE_HEADER_MAGIC;
    s_dsc.header.cf = LV_COLOR_FORMAT_RGB565;
    s_dsc.header.w = kPlayerEdge;
    s_dsc.header.h = kPlayerEdge;
    s_dsc.header.stride = kPlayerEdge * sizeof(uint16_t);
    s_dsc.data_size = kBytes;
    s_dsc.data = reinterpret_cast<const uint8_t *>(s_pixels);
    return &s_dsc;
}

void draw_heart(lv_color32_t *dst, bool liked)
{
    constexpr lv_point_t outline[] = {
        {12, 6}, {15, 4}, {18, 4}, {21, 6}, {22, 9}, {21, 12},
        {18, 15}, {12, 21}, {6, 15}, {3, 12}, {2, 9}, {3, 6}, {6, 4}, {9, 4},
    };
    for (int y = 0; y < kHeartH; ++y) {
        for (int x = 0; x < kHeartW; ++x) {
            int covered = 0;
            for (const float dy : {0.25f, 0.75f}) {
                for (const float dx : {0.25f, 0.75f}) {
                    const float px = x + dx;
                    const float py = y + dy;
                    bool inside = false;
                    bool near_edge = false;
                    for (size_t i = 0; i < std::size(outline); ++i) {
                        const auto &a = outline[i];
                        const auto &b = outline[(i + 1) % std::size(outline)];
                        const float ex = b.x - a.x;
                        const float ey = b.y - a.y;
                        const float t = std::clamp(((px - a.x) * ex + (py - a.y) * ey) / (ex * ex + ey * ey), 0.f, 1.f);
                        const float rx = px - a.x - t * ex;
                        const float ry = py - a.y - t * ey;
                        near_edge |= rx * rx + ry * ry <= 1.0f;
                        if ((a.y > py) != (b.y > py) && px < a.x + (py - a.y) * ex / ey) inside = !inside;
                    }
                    covered += liked ? inside || near_edge : near_edge;
                }
            }
            const auto alpha = static_cast<uint8_t>(covered * 255 / 4);
            dst[y * kHeartW + x] = liked ? lv_color32_make(238, 41, 73, alpha) :
                                         lv_color32_make(242, 242, 247, alpha);
        }
    }
}

std::string url_encode(const std::string &in)
{
    static constexpr char kHex[] = "0123456789ABCDEF";
    std::string out;
    out.reserve(in.size() * 2);
    for (unsigned char c : in) {
        if ((c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') ||
            c == '-' || c == '_' || c == '.' || c == '~') {
            out.push_back(static_cast<char>(c));
        } else if (c == ' ') {
            out.push_back('+');
        } else {
            out.push_back('%');
            out.push_back(kHex[(c >> 4) & 0x0F]);
            out.push_back(kHex[c & 0x0F]);
        }
    }
    return out;
}

bool http_json_call(const std::string &url, esp_http_client_method_t method, int &out_status, std::string &out_body)
{
    out_status = 0;
    out_body.clear();
    if (url.empty()) return false;

    esp_http_client_config_t cfg = {};
    cfg.url = url.c_str();
    cfg.method = method;
    cfg.timeout_ms = 9000;
    cfg.user_agent = "VoCat-S31/1.0";
    cfg.crt_bundle_attach = esp_crt_bundle_attach;
    cfg.buffer_size = 2048;
    cfg.buffer_size_tx = 1024;

    esp_http_client_handle_t client = esp_http_client_init(&cfg);
    if (!client) return false;

    bool ok = false;
    if (esp_http_client_open(client, 0) == ESP_OK) {
        (void)esp_http_client_fetch_headers(client);
        out_status = esp_http_client_get_status_code(client);
        if (out_status > 0) watch_cloud::CloudClient::get_instance().note_internet_available();
        char buf[512];
        while (true) {
            const int n = esp_http_client_read(client, buf, sizeof(buf));
            if (n == 0) {
                ok = esp_http_client_is_complete_data_received(client);
                break;
            }
            if (n < 0 || static_cast<size_t>(n) > kMaxHttpJsonBytes - out_body.size()) {
                break;
            }
            out_body.append(buf, static_cast<size_t>(n));
        }
        esp_http_client_close(client);
    }
    esp_http_client_cleanup(client);
    return ok && !out_body.empty();
}

std::string json_str(const cJSON *obj, const char *key, const char *fallback = "")
{
    const cJSON *v = obj ? cJSON_GetObjectItemCaseSensitive(obj, key) : nullptr;
    return (cJSON_IsString(v) && v->valuestring) ? std::string(v->valuestring) : std::string(fallback);
}

int64_t json_i64(const cJSON *obj, const char *key, int64_t fallback = 0)
{
    const cJSON *v = obj ? cJSON_GetObjectItemCaseSensitive(obj, key) : nullptr;
    return cJSON_IsNumber(v) ? static_cast<int64_t>(v->valuedouble) : fallback;
}

bool json_bool(const cJSON *obj, const char *key, bool fallback = false)
{
    const cJSON *v = obj ? cJSON_GetObjectItemCaseSensitive(obj, key) : nullptr;
    if (cJSON_IsBool(v)) return cJSON_IsTrue(v);
    if (cJSON_IsNumber(v)) return v->valueint != 0;
    return fallback;
}

std::string parse_detail_err(const std::string &body, const char *fallback)
{
    cJSON *root = cJSON_ParseWithOpts(body.c_str(), nullptr, true);
    if (!root) return fallback;
    std::string detail = json_str(root, "detail");
    if (detail.empty()) detail = json_str(root, "message");
    if (detail.empty()) detail = json_str(root, "reason");
    cJSON_Delete(root);
    return detail.empty() ? std::string(fallback) : detail;
}

    constexpr size_t kMaxSavedQueueSongs = 80;
    constexpr size_t kMaxSavedLikedSongs = 60;
    constexpr size_t kMaxQueueJsonBytes = 30000;
    constexpr size_t kMaxLikedJsonBytes = 28000;

cJSON *serialize_song_obj(const ScreenNetease::OnlineSong &s, bool force_liked = false)
{
    cJSON *o = cJSON_CreateObject();
    if (!o) return nullptr;
    cJSON_AddNumberToObject(o, "id", static_cast<double>(s.id));
    cJSON_AddStringToObject(o, "title", s.title.c_str());
    cJSON_AddStringToObject(o, "artist", s.artist.c_str());
    cJSON_AddStringToObject(o, "album", s.album.c_str());
    cJSON_AddNumberToObject(o, "duration_ms", static_cast<double>(s.duration_ms));
    cJSON_AddNumberToObject(o, "fee", s.fee);
    cJSON_AddBoolToObject(o, "liked", force_liked || s.liked);
    return o;
}

bool parse_song_obj(const cJSON *it, ScreenNetease::OnlineSong &out)
{
    if (!cJSON_IsObject(it)) return false;
    ScreenNetease::OnlineSong s;
    s.id = json_i64(it, "id", 0);
    s.title = json_str(it, "title");
    s.artist = json_str(it, "artist", "网易云音乐");
    s.album = json_str(it, "album");
    s.duration_ms = static_cast<uint32_t>(std::max<int64_t>(0, json_i64(it, "duration_ms", 0)));
    s.fee = static_cast<int>(json_i64(it, "fee", 0));
    s.liked = json_bool(it, "liked", false);
    if (s.id <= 0 || s.title.empty()) return false;
    out = std::move(s);
    return true;
}

void parse_song_array(const cJSON *arr, const std::vector<int64_t> &liked_ids,
                      std::vector<ScreenNetease::OnlineSong> &out)
{
    out.clear();
    if (!cJSON_IsArray(arr)) return;
    const cJSON *it = nullptr;
    cJSON_ArrayForEach(it, arr) {
        ScreenNetease::OnlineSong s;
        s.id = json_i64(it, "id", 0);
        s.title = json_str(it, "title");
        s.artist = json_str(it, "artist", "网易云音乐");
        s.album = json_str(it, "album");
        s.duration_ms = static_cast<uint32_t>(std::max<int64_t>(0, json_i64(it, "duration_ms", 0)));
        s.fee = static_cast<int>(json_i64(it, "fee", 0));
        s.liked = json_bool(it, "liked", false) ||
                  (std::find(liked_ids.begin(), liked_ids.end(), s.id) != liked_ids.end());
        if (s.id > 0 && !s.title.empty()) out.push_back(std::move(s));
    }
}

lv_obj_t *create_netease_emblem(lv_obj_t *parent, int diameter)
{
    lv_obj_t *disc = lv_obj_create(parent);
    lv_obj_remove_style_all(disc);
    lv_obj_set_size(disc, diameter, diameter);
    lv_obj_set_style_radius(disc, LV_RADIUS_CIRCLE, 0);
    lv_obj_set_style_bg_color(disc, col(kNeRed), 0);
    lv_obj_set_style_bg_opa(disc, LV_OPA_COVER, 0);
    lv_obj_remove_flag(disc, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_remove_flag(disc, LV_OBJ_FLAG_SCROLLABLE);

    auto make_arc = [&](int sz, int16_t a1, int16_t a2) {
        lv_obj_t *arc = lv_arc_create(disc);
        lv_obj_remove_style_all(arc);
        lv_obj_set_size(arc, sz, sz);
        lv_obj_center(arc);
        lv_arc_set_bg_angles(arc, a1, a2);
        lv_arc_set_angles(arc, a1, a2);
        lv_obj_set_style_arc_width(arc, std::max(2, diameter / 15), LV_PART_INDICATOR);
        lv_obj_set_style_arc_color(arc, lv_color_white(), LV_PART_INDICATOR);
        lv_obj_set_style_arc_rounded(arc, true, LV_PART_INDICATOR);
        lv_obj_set_style_arc_opa(arc, LV_OPA_TRANSP, LV_PART_MAIN);
        lv_obj_set_style_bg_opa(arc, LV_OPA_TRANSP, LV_PART_KNOB);
        lv_obj_remove_flag(arc, LV_OBJ_FLAG_CLICKABLE);
        lv_obj_remove_flag(arc, LV_OBJ_FLAG_SCROLLABLE);
        return arc;
    };

    make_arc(diameter * 68 / 100, 120, 20);
    make_arc(diameter * 38 / 100, 330, 235);

    lv_obj_t *stem = lv_obj_create(disc);
    lv_obj_remove_style_all(stem);
    lv_obj_set_size(stem, std::max(2, diameter / 15), diameter * 34 / 100);
    lv_obj_set_pos(stem, diameter * 51 / 100, diameter * 20 / 100);
    lv_obj_set_style_radius(stem, 2, 0);
    lv_obj_set_style_bg_color(stem, lv_color_white(), 0);
    lv_obj_set_style_bg_opa(stem, LV_OPA_COVER, 0);
    lv_obj_remove_flag(stem, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_remove_flag(stem, LV_OBJ_FLAG_SCROLLABLE);

    lv_obj_t *dot = lv_obj_create(disc);
    lv_obj_remove_style_all(dot);
    const int ds = std::max(4, diameter * 13 / 100);
    lv_obj_set_size(dot, ds, ds);
    lv_obj_center(dot);
    lv_obj_set_style_radius(dot, LV_RADIUS_CIRCLE, 0);
    lv_obj_set_style_bg_color(dot, lv_color_white(), 0);
    lv_obj_set_style_bg_opa(dot, LV_OPA_COVER, 0);
    lv_obj_remove_flag(dot, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_remove_flag(dot, LV_OBJ_FLAG_SCROLLABLE);
    return disc;
}

lv_obj_t *make_clean_btn(lv_obj_t *parent, const char *text, uint32_t bg, uint32_t press_bg,
                         uint32_t fg, const lv_font_t *font, int w, int h,
                         lv_event_cb_t cb, void *ud, BtnAct act = BtnAct::Back, lv_obj_t **lbl_out = nullptr,
                         int radius = -1)
{
    lv_obj_t *btn = lv_obj_create(parent);
    watch_ui::style_card(btn, bg, radius >= 0 ? radius : (h / 2), 0);
    watch_ui::attach_press_style(btn, press_bg);
    lv_obj_set_size(btn, w, h);
    lv_obj_add_flag(btn, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_remove_flag(btn, LV_OBJ_FLAG_SCROLL_ON_FOCUS);
    lv_obj_set_user_data(btn, reinterpret_cast<void *>(static_cast<uintptr_t>(act)));
    if (cb) lv_obj_add_event_cb(btn, cb, LV_EVENT_SHORT_CLICKED, ud);
    if (text && text[0]) {
        lv_obj_t *lbl = lv_label_create(btn);
        lv_obj_set_style_text_font(lbl, font, 0);
        lv_obj_set_style_text_color(lbl, col(fg), 0);
        lv_label_set_text(lbl, text);
        lv_obj_center(lbl);
        if (lbl_out) *lbl_out = lbl;
    } else if (lbl_out) {
        *lbl_out = nullptr;
    }
    return btn;
}

lv_obj_t *center_heading(lv_obj_t *parent, const char *title, int y)
{
    auto *label = lv_label_create(parent);
    lv_obj_set_style_text_font(label, &font_ui_20, 0);
    lv_obj_set_style_text_color(label, col(kText), 0);
    lv_obj_set_style_text_align(label, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_set_width(label, 150);
    lv_label_set_long_mode(label, LV_LABEL_LONG_DOT);
    lv_label_set_text(label, title);
    lv_obj_align(label, LV_ALIGN_TOP_MID, 0, y);
    return label;
}

void set_lyric_time(lv_obj_t *lbl, uint32_t elapsed_ms, uint32_t duration_ms)
{
    if (!lbl) return;
    const unsigned elapsed = elapsed_ms / 1000;
    const unsigned duration = duration_ms / 1000;
    char text[29];
    if (duration_ms) snprintf(text, sizeof(text), "%02u:%02u / %02u:%02u",
                               elapsed / 60, elapsed % 60, duration / 60, duration % 60);
    else snprintf(text, sizeof(text), "%02u:%02u / --:--", elapsed / 60, elapsed % 60);
    if (std::strcmp(lv_label_get_text(lbl), text) != 0) lv_label_set_text(lbl, text);
}

bool is_valid_lyric_utf8(std::string_view s)
{
    const auto *p = reinterpret_cast<const unsigned char *>(s.data());
    const size_t n = s.size();
    for (size_t i = 0; i < n;) {
        const unsigned char c = p[i];
        if (c < 0x80) {
            if (c < 0x20 && c != '\t' && c != '\r' && c != '\n') return false;
            ++i;
            continue;
        }
        size_t len = 0;
        uint32_t cp = 0;
        if ((c & 0xE0) == 0xC0) {
            len = 2;
            cp = c & 0x1F;
            if (cp < 0x02) return false;
        } else if ((c & 0xF0) == 0xE0) {
            len = 3;
            cp = c & 0x0F;
        } else if ((c & 0xF8) == 0xF0) {
            len = 4;
            cp = c & 0x07;
        } else {
            return false;
        }
        if (i + len > n) return false;
        for (size_t k = 1; k < len; ++k) {
            if ((p[i + k] & 0xC0) != 0x80) return false;
            cp = (cp << 6) | (p[i + k] & 0x3F);
        }
        if ((len == 3 && (cp < 0x0800 || (cp >= 0xD800 && cp <= 0xDFFF) || cp == 0xFFFD)) ||
            (len == 4 && (cp < 0x10000 || cp > 0x10FFFF))) {
            return false;
        }
        i += len;
    }
    return true;
}

bool is_lyric_credit_line(const std::string &raw)
{
    const auto delimiter = raw.find_first_of(":");
    const auto chinese_delimiter = raw.find("：");
    auto prefix = raw.substr(0, std::min(delimiter, chinese_delimiter));
    const auto last = prefix.find_last_not_of(" \t");
    if (last == std::string::npos) return false;
    prefix.erase(last + 1);
    return prefix == "作词" || prefix == "作曲" || prefix == "编曲" || prefix == "制作人" ||
           prefix == "混音" || prefix == "母带" || prefix == "监制";
}

// Validate whether a cached lyric JSON (.lrc or downloaded .mp3.json) is complete.
// Missing/empty lines, truncated JSON, invalid UTF-8/U+FFFD, mismatched song_id,
// failed "ok":false payloads, or zeroed synced timestamps trigger an automatic cloud refetch.
bool is_lyric_cache_complete(const std::string &json, int64_t expected_song_id)
{
    if (json.empty()) return false;
    cJSON *root = cJSON_ParseWithOpts(json.c_str(), nullptr, true);
    if (!root || !cJSON_IsObject(root)) {
        if (root) cJSON_Delete(root);
        return false;
    }
    bool complete = false;
    do {
        const cJSON *ok_item = cJSON_GetObjectItemCaseSensitive(root, "ok");
        if (ok_item && !cJSON_IsTrue(ok_item)) break;
        const cJSON *id_item = cJSON_GetObjectItemCaseSensitive(root, "song_id");
        if (expected_song_id > 0 && id_item) {
            if (!cJSON_IsNumber(id_item) || static_cast<int64_t>(id_item->valuedouble) != expected_song_id) break;
        }
        const cJSON *lines = cJSON_GetObjectItemCaseSensitive(root, "lines");
        if (!cJSON_IsArray(lines)) break;
        const bool instrumental = json_bool(root, "instrumental", false);
        const bool synced = json_bool(root, "synced", false);
        if (instrumental) {
            // Only trust a cached instrumental marker if it came from a valid ok:true response.
            complete = ok_item && cJSON_IsTrue(ok_item);
            break;
        }
        int total_lines = 0;
        int usable_lines = 0;
        int valid_timestamps = 0;
        int nonzero_timestamps = 0;
        bool corrupt = false;
        const cJSON *it = nullptr;
        cJSON_ArrayForEach(it, lines) {
            ++total_lines;
            if (!cJSON_IsObject(it)) {
                corrupt = true;
                break;
            }
            const cJSON *s_item = cJSON_GetObjectItemCaseSensitive(it, "s");
            if (!cJSON_IsString(s_item) || !s_item->valuestring) {
                corrupt = true;
                break;
            }
            const std::string raw(s_item->valuestring);
            if (!is_valid_lyric_utf8(raw)) {
                corrupt = true;
                break;
            }
            const cJSON *t_item = cJSON_GetObjectItemCaseSensitive(it, "t");
            if (cJSON_IsNumber(t_item) && t_item->valuedouble >= 0.0) {
                ++valid_timestamps;
                if (t_item->valuedouble > 0.0) ++nonzero_timestamps;
            }
            if (!is_lyric_credit_line(raw)) {
                const auto normalized = watch_ui::normalize_lyric_text(raw);
                if (normalized.find_first_not_of(" \t,.!?-") != std::string::npos) {
                    ++usable_lines;
                }
            }
        }
        if (corrupt || usable_lines == 0) break;
        if (synced && (valid_timestamps != total_lines || (usable_lines >= 3 && nonzero_timestamps == 0))) break;
        complete = true;
    } while (false);
    cJSON_Delete(root);
    return complete;
}

std::string request_lyric_json(int64_t song_id)
{
    std::string cached;
    if (media::netease_cache::load_cached_lyric(song_id, cached)) {
        if (is_lyric_cache_complete(cached, song_id)) return cached;
        ESP_LOGW("Netease", "Cached lyric incomplete for song %lld, refetching from cloud",
                 static_cast<long long>(song_id));
    }
    const std::string id = std::to_string(song_id);
    const auto url = watch_cloud::build_signed_device_url("/api/device/netease/lyric", "song_id=" + id, "netease:lyric:" + id);
    std::string fresh;
    int code = 0;
    if (!url.empty() && http_json_call(url, HTTP_METHOD_GET, code, fresh) && code == 200) {
        if (is_lyric_cache_complete(fresh, song_id)) {
            media::netease_cache::save_cached_lyric(song_id, fresh);
            return fresh;
        }
        if (cached.empty() && !fresh.empty()) return fresh;
    }
    return cached;
}

void save_recent_cache_json(const std::vector<std::string> &recents)
{
    cJSON *arr = cJSON_CreateArray();
    for (const auto &s : recents) {
        cJSON_AddItemToArray(arr, cJSON_CreateString(s.c_str()));
    }
    char *printed = cJSON_PrintUnformatted(arr);
    cJSON_Delete(arr);
    if (!printed) return;
    std::string json(printed);
    cJSON_free(printed);
    Display::get_instance().send_storage_task([json = std::move(json)]() {
        media::netease_cache::save_cached_file("netease_recent.json", json);
    });
}

}  // namespace

ScreenNetease::ScreenNetease()
    : StateBase(BROOKESIA_DESCRIBE_TO_STR(DisplayScreen::Netease))
{
    init_screen_ = lv_screen_active();
    build_ui();
    theme_listener_ = watch_ui::add_theme_listener([this]() { apply_theme_styles(); });
    media::MusicSession::get_instance().set_netease_controller(
        [this](const std::string &action) { return handle_media_control(action); });
}

ScreenNetease::~ScreenNetease()
{
    media::MusicSession::get_instance().set_netease_controller(nullptr);
    watch_ui::remove_theme_listener(theme_listener_);
    theme_listener_ = 0;
    ++*req_gen_;
    ++*kb_pinyin_gen_;
    stop_qr_timer();
    if (refresh_timer_) {
        lv_timer_delete(refresh_timer_);
        refresh_timer_ = nullptr;
    }
    if (lyric_tick_timer_) {
        lv_timer_delete(lyric_tick_timer_);
        lyric_tick_timer_ = nullptr;
    }
    if (voice_timer_) {
        lv_timer_delete(voice_timer_);
        voice_timer_ = nullptr;
    }
    if (voice_reset_timer_) {
        lv_timer_delete(voice_reset_timer_);
        voice_reset_timer_ = nullptr;
    }
    if (hw_recog_timer_) {
        lv_timer_delete(hw_recog_timer_);
        hw_recog_timer_ = nullptr;
    }
    if (kb_pinyin_timer_) {
        lv_timer_delete(kb_pinyin_timer_);
        kb_pinyin_timer_ = nullptr;
    }
    if (toast_timer_) {
        lv_timer_delete(toast_timer_);
        toast_timer_ = nullptr;
    }
    destroy_ui();
}

void ScreenNetease::on_ui_btn(lv_event_t *e)
{
    if (!Display::get_instance().is_click_allowed()) return;
    auto *self = static_cast<ScreenNetease *>(lv_event_get_user_data(e));
    auto *tgt = static_cast<lv_obj_t *>(lv_event_get_current_target(e));
    if (!self || !tgt) return;
    if (self->view_ == View::Menu && !self->rendered_tab_matches()) {
        for (auto *obj = tgt; obj; obj = lv_obj_get_parent(obj)) {
            if (obj == self->list_container_) return;
        }
    }
    const auto act = static_cast<BtnAct>(reinterpret_cast<uintptr_t>(lv_obj_get_user_data(tgt)));
    netease_trace::mark(netease_trace::Step::Click, static_cast<int>(act), static_cast<int>(self->view_));
    switch (act) {
    case BtnAct::TabPlaylist: self->set_tab(Tab::Playlist); break;
    case BtnAct::TabSearch: self->set_tab(Tab::Search); break;
    case BtnAct::TabDownloads: self->set_tab(Tab::Downloads); break;
    case BtnAct::TabOffline:
        self->offline_external_ = false;
        self->set_tab(Tab::Offline);
        break;
    case BtnAct::OfflineDownloads:
    case BtnAct::OfflineExternal:
        self->offline_external_ = act == BtnAct::OfflineExternal;
        self->rebuild_active_tab();
        break;
    case BtnAct::TabAccount: self->set_tab(Tab::Account); break;
    case BtnAct::ToggleQuality:
        watch_config::update_and_save([](watch_config::Config &cfg) { cfg.netease_high_quality = !cfg.netease_high_quality; });
        self->rebuild_active_tab();
        break;
    case BtnAct::CacheQuality:
        self->quality_page_ = 0;
        self->set_tab(Tab::CacheQuality);
        self->scan_quality_upgrades();
        break;
    case BtnAct::UpgradeAll: self->start_quality_upgrade(-1); break;
    case BtnAct::QualityPrev:
        if (self->quality_page_ > 0) --self->quality_page_;
        self->rebuild_active_tab();
        break;
    case BtnAct::QualityNext:
        if ((self->quality_page_ + 1) * 10 < self->quality_upgrades_.size()) ++self->quality_page_;
        self->rebuild_active_tab();
        break;
    case BtnAct::OpenPlayer:
        self->player_from_pill_ = self->tab_ != Tab::Account && self->tab_ != Tab::Profile &&
                                  self->tab_ != Tab::CacheQuality;
        if (self->player_from_pill_) lv_obj_get_coords(tgt, &self->player_origin_);
        self->set_view(View::Player);
        if (self->player_from_pill_) {
            lv_obj_remove_flag(self->menu_view_, LV_OBJ_FLAG_HIDDEN);
            self->animate_panel(self->player_clip_, self->player_origin_, kPlayerBaseColor, true);
        }
        break;
    case BtnAct::OpenMenu:
        if (self->player_from_pill_ && !lv_obj_has_flag(self->now_pill_, LV_OBJ_FLAG_HIDDEN)) {
            lv_obj_remove_flag(self->menu_view_, LV_OBJ_FLAG_HIDDEN);
            self->animate_panel(self->player_clip_, self->player_origin_, kPlayerBaseColor, false);
        } else {
            self->set_view(View::Menu, 16);
            self->set_tab(Tab::Browse);
        }
        break;
    case BtnAct::OpenLyrics: {
        lv_obj_get_coords(tgt, &self->lyrics_origin_);
        self->lyrics_has_origin_ = true;
        self->set_view(View::Lyrics);
        self->animate_panel(self->lyrics_clip_, self->lyrics_origin_, 0, true);
        break;
    }
    case BtnAct::StartQr: self->start_qr_login(); break;
    case BtnAct::Back: self->handle_back(); break;
    case BtnAct::Prev: self->step_track(-1); break;
    case BtnAct::PlayPause: self->toggle_play_pause(); break;
    case BtnAct::Next: self->step_track(1); break;
    case BtnAct::ToggleLike: self->toggle_like_current(); break;
    case BtnAct::ConfirmUnlike:
        self->close_unlike_modal();
        self->perform_like_toggle(false);
        break;
    case BtnAct::CancelUnlike: self->close_unlike_modal(); break;
    case BtnAct::VolOpen: self->set_vol_popup(true); break;
    case BtnAct::VolClose: self->set_vol_popup(false); break;
    case BtnAct::MoreOpen: self->set_more_popup(true, true); break;
    case BtnAct::MoreClose: self->set_more_popup(false, true); break;
    case BtnAct::MoreDl:
        self->toggle_player_download();
        break;
    case BtnAct::MoreMode:
        self->play_mode_ = static_cast<PlayMode>((static_cast<int>(self->play_mode_) + 1) % 3);
        if (self->play_mode_ == PlayMode::Shuffle) {
            self->shuffle_seed_ = esp_random();
            if (self->is_network_available() && self->using_liked_queue_ && self->liked_has_more_ &&
                !self->liked_loading_ && self->liked_songs_.size() < 60) {
                self->load_liked_page(self->liked_next_offset_, false, false);
            }
        }
        self->queue_focus_current_ = true;
        self->save_playback_queue();
        self->set_more_popup(true);
        break;
    case BtnAct::OpenQueue:
        Display::get_instance().reveal_from(tgt, [self] {
            self->set_more_popup(false);
            self->queue_focus_current_ = true;
            self->queue_auto_advance_ = false;
            self->set_view(View::Menu);
            self->set_tab(Tab::Queue);
            if (self->is_network_available()) {
                if (self->using_playlist_queue_ && self->active_playlist_id_ > 0 && self->active_songs_.empty() &&
                    !self->pl_tracks_loading_) {
                    self->load_playlist_tracks(self->active_playlist_id_, self->active_playlist_name_, 0, false);
                } else if (self->using_liked_queue_ && self->liked_songs_.empty() && !self->liked_loading_) {
                    self->load_liked_page(0, false);
                } else if (self->voice_liked_total_ > 0 && self->active_idx_ < 0 &&
                           self->current_liked_global_idx_ >= 0 && !self->queue_window_loading_) {
                    const int target_off = (self->current_liked_global_idx_ / kLikedFetchCount) * kLikedFetchCount;
                    self->load_queue_liked_window(target_off, self->current_liked_global_idx_);
                }
                self->liked_check_due_us_ = 0;
                self->refresh_current_favorite();
                if (!self->status_received_ && !self->status_loading_ &&
                    watch_cloud::CloudClient::get_instance().snapshot().bound) {
                    self->fetch_status_and_liked(false);
                }
            }
        }, 155, Display::RevealTarget::InPlace);
        break;
    case BtnAct::SongNext: {
        auto song = std::move(self->action_song_);
        self->close_song_actions();
        std::erase_if(self->next_songs_, [&](const OnlineSong &entry) { return entry.id == song.id; });
        if (self->next_songs_.size() >= 10) self->next_songs_.pop_back();
        self->next_songs_.insert(self->next_songs_.begin(), std::move(song));
        self->save_playback_queue();
        self->show_toast("已添加到下一首", 1500);
        break;
    }
    case BtnAct::SongDownload: {
        auto song = std::move(self->action_song_);
        self->close_song_actions();
        self->download_or_promote_song(song, false);
        break;
    }
    case BtnAct::SongActionsClose: self->close_song_actions(); break;
    case BtnAct::OpenBind: Display::get_instance().open_cloud_bind_direct(); break;
    case BtnAct::RefreshStatus:
        if (!self->is_network_available()) self->show_toast("当前无网络，无法刷新");
        else self->fetch_status_and_liked(false);
        break;
    case BtnAct::SrcLiked:
        self->pl_src_ = PlaylistSource::Liked;
        if (self->logged_in_ && self->liked_songs_.empty() && self->is_network_available()) self->load_liked_page(0, false);
        else self->rebuild_active_tab();
        break;
    case BtnAct::SrcDaily:
        self->pl_src_ = PlaylistSource::Daily;
        if (self->logged_in_ && self->daily_songs_.empty() && self->is_network_available()) self->fetch_daily_recommend(false);
        else self->rebuild_active_tab();
        break;
    case BtnAct::SrcPlaylists:
        self->pl_src_ = PlaylistSource::UserPlaylists;
        if (self->logged_in_ && self->user_playlists_.empty() && self->is_network_available()) self->fetch_user_playlists(false);
        else self->rebuild_active_tab();
        break;
    case BtnAct::RefreshList:
        if (!self->is_network_available()) {
            self->show_toast("当前无网络，无法刷新");
            break;
        }
        if (self->pl_src_ == PlaylistSource::Liked) self->fetch_status_and_liked(true);
        else if (self->pl_src_ == PlaylistSource::Daily) self->fetch_daily_recommend(true);
        else if (self->pl_src_ == PlaylistSource::UserPlaylists) self->fetch_user_playlists(true);
        else if (self->pl_src_ == PlaylistSource::PlaylistTracks && self->selected_pl_id_ > 0) {
            self->load_playlist_tracks(self->selected_pl_id_, self->selected_pl_name_, 0, true);
        }
        break;
    case BtnAct::BackPlaylists:
        self->menu_returning_ = true;
        self->pl_src_ = PlaylistSource::UserPlaylists;
        self->rebuild_active_tab();
        break;
    case BtnAct::LoadMoreLiked: {
        if (self->tab_ == Tab::Queue) {
            const bool online_q = self->active_is_online_ && (!self->playing_queued_song_ || self->pre_queue_online_);
            const bool liked_preview = !online_q && self->current_local_.url.empty() && !self->liked_songs_.empty();
            const int extra = static_cast<int>(self->next_songs_.size()) + (self->playing_queued_song_ ? 1 : 0);
            int loaded = extra;
            if (online_q || liked_preview) {
                const auto &songs = self->active_songs_.empty() || liked_preview ? self->liked_songs_ : self->active_songs_;
                loaded += static_cast<int>(songs.size());
            } else {
                constexpr std::string_view prefix = "file://sdcard/music/netease/";
                const bool downloaded = self->current_local_.url.starts_with(prefix);
                for (const auto &tr : self->offline_songs_) {
                    if (self->current_local_.url.empty() || tr.url.starts_with(prefix) == downloaded) ++loaded;
                }
            }
            const bool windowed_liked = online_q && !self->using_liked_queue_ && !self->using_playlist_queue_ &&
                                        self->voice_liked_total_ > 0 && self->play_mode_ != PlayMode::Shuffle;
            const int next = self->queue_view_start_ + kLikedRows;
            if (next < loaded) {
                self->queue_view_start_ = next;
                self->queue_focus_current_ = false;
                self->rebuild_active_tab();
            } else if (windowed_liked && !self->queue_window_loading_ && !self->voice_liked_loading_) {
                const int next_off = self->voice_liked_offset_ + static_cast<int>(self->active_songs_.size());
                if (next_off < self->voice_liked_total_) {
                    if (!self->is_network_available()) {
                        self->show_toast("当前无网络，需联网加载更多");
                    } else {
                        self->queue_focus_current_ = false;
                        self->load_queue_liked_window(next_off, next_off);
                    }
                }
            } else if ((self->using_liked_queue_ || liked_preview) && self->liked_has_more_ && !self->liked_loading_) {
                if (!self->is_network_available()) {
                    self->show_toast("当前无网络，需联网加载更多");
                } else {
                    self->queue_auto_advance_ = true;
                    self->load_liked_page(self->liked_next_offset_, false, false);
                }
            } else if (self->using_playlist_queue_ && self->active_playlist_has_more_ &&
                       !self->pl_tracks_loading_ && self->active_playlist_id_ > 0) {
                if (!self->is_network_available()) {
                    self->show_toast("当前无网络，需联网加载更多");
                } else {
                    self->load_playlist_tracks(self->active_playlist_id_, self->active_playlist_name_,
                                               self->active_playlist_next_offset_, false, PlaylistFetch::Queue);
                }
            }
            break;
        }
        if (self->pl_src_ == PlaylistSource::Daily) {
            if (self->daily_view_start_ + kLikedRows < static_cast<int>(self->daily_songs_.size())) {
                self->daily_view_start_ += kLikedRows;
                self->rebuild_active_tab();
            }
            break;
        }
        const int next = self->liked_view_start_ + kLikedRows;
        if (next < static_cast<int>(self->liked_songs_.size())) {
            self->liked_view_start_ = next;
            self->rebuild_active_tab();
        } else if (self->liked_has_more_) {
            if (!self->is_network_available()) {
                self->show_toast("当前无网络，需联网加载更多");
            } else {
                self->load_liked_page(self->liked_next_offset_, false, true);
            }
        }
        break;
    }
    case BtnAct::PrevLiked: {
        if (self->tab_ == Tab::Queue) {
            const bool online_q = self->active_is_online_ && (!self->playing_queued_song_ || self->pre_queue_online_);
            const bool windowed_liked = online_q && !self->using_liked_queue_ && !self->using_playlist_queue_ &&
                                        self->voice_liked_total_ > 0 && self->play_mode_ != PlayMode::Shuffle;
            if (self->queue_view_start_ >= kLikedRows) {
                self->queue_view_start_ = std::max(0, self->queue_view_start_ - kLikedRows);
                self->queue_focus_current_ = false;
                self->rebuild_active_tab();
            } else if (windowed_liked && self->voice_liked_offset_ > 0 &&
                       !self->queue_window_loading_ && !self->voice_liked_loading_) {
                if (!self->is_network_available()) {
                    self->show_toast("当前无网络，需联网加载更多");
                } else {
                    const int prev_off = std::max(0, self->voice_liked_offset_ - kLikedFetchCount);
                    const int focus_global = std::max(prev_off, self->voice_liked_offset_ - 1);
                    self->queue_focus_current_ = false;
                    self->load_queue_liked_window(prev_off, focus_global);
                }
            } else if (online_q && self->using_playlist_queue_ && self->active_playlist_base_ > 0) {
                self->load_playlist_tracks(self->active_playlist_id_, self->active_playlist_name_,
                    std::max(0, self->active_playlist_base_ - kLikedFetchCount), false, PlaylistFetch::QueuePrevious);
            } else {
                self->queue_view_start_ = 0;
                self->queue_focus_current_ = false;
                self->rebuild_active_tab();
            }
            break;
        }
        auto &start = self->pl_src_ == PlaylistSource::Daily ? self->daily_view_start_ : self->liked_view_start_;
        start = std::max(0, start - kLikedRows);
        self->rebuild_active_tab();
        break;
    }
    case BtnAct::LoadMorePl:
        if (!self->is_network_available()) {
            self->show_toast("当前无网络，需联网加载更多");
        } else if (!self->pl_tracks_loading_ && self->selected_pl_id_ > 0) {
            self->load_playlist_tracks(self->selected_pl_id_, self->selected_pl_name_, self->pl_offset_ + kLikedFetchCount, false);
        }
        break;
    case BtnAct::RefreshLocal:
        self->scan_offline_songs();
        break;
    case BtnAct::OpenLiked:
        self->set_more_popup(false);
        self->set_view(View::Menu);
        self->pl_src_ = PlaylistSource::Liked;
        self->set_tab(Tab::Playlist);
        break;
    case BtnAct::OpenDaily:
        self->pl_src_ = PlaylistSource::Daily;
        self->set_tab(Tab::Playlist);
        break;
    case BtnAct::OpenPlaylists:
        self->pl_src_ = PlaylistSource::UserPlaylists;
        self->set_tab(Tab::Playlist);
        break;
    case BtnAct::OpenCharts: self->set_tab(Tab::Charts); break;
    case BtnAct::OpenRecent: self->set_tab(Tab::Recent); break;
    case BtnAct::OpenProfile:
        if (self->logged_in_) self->set_tab(Tab::Profile);
        else self->start_qr_login();
        break;
    case BtnAct::ClearCache:
        self->show_logout_modal(true);
        break;
    case BtnAct::DoClearCache:
        self->close_logout_modal();
        if (self->current_play_url_.starts_with("file://sdcard/music/.netease_cache/") &&
                (self->play_state_ != 0 || self->buffering_)) {
            self->last_error_ = "暂停并切换歌曲后再清理";
            self->rebuild_active_tab();
            break;
        }
        self->recent_plays_.clear();
        self->cached_song_ids_.clear();
        self->save_recent_plays();
        self->last_error_.clear();
        Display::get_instance().send_storage_task([self]() {
            media::netease_cache::clear_audio_cache();
            self->refresh_cache_stats();
        });
        break;
    case BtnAct::OpenHwSearch:
        self->input_query_.clear();
        self->search_return_view_ = View::Menu;
        self->set_view(View::HandwritingSearch, 16);
        break;
    case BtnAct::OpenPinyinSearch:
        self->input_query_.clear();
        self->py_return_view_ = View::Menu;
        self->set_view(View::PinyinSearch, 16);
        break;
    case BtnAct::StartVoiceTap:
        if (self->voice_mode_ == 0 && !self->voice_holding_) {
            self->set_voice_ui_state(3, "请按住按钮说出歌名");
        }
        break;
    case BtnAct::ShowLogout:
        if (!self->is_network_available()) self->show_toast("当前无网络，需联网退出账号");
        else self->show_logout_modal();
        break;
    case BtnAct::CloseLogout: self->close_logout_modal(); break;
    case BtnAct::DoLogout:
        self->close_logout_modal();
        self->perform_logout();
        break;
    case BtnAct::BindCloseOffline:
        self->close_bind_prompt_overlay();
        self->set_view(View::Menu);
        self->set_tab(Tab::Offline);
        break;
    case BtnAct::BindOpenCloud:
        self->close_bind_prompt_overlay();
        Display::get_instance().open_cloud_bind_direct();
        break;
    }
}

void ScreenNetease::on_list_track_click(lv_event_t *e)
{
    if (!Display::get_instance().is_click_allowed()) return;
    auto *self = static_cast<ScreenNetease *>(lv_event_get_user_data(e));
    auto *tgt = static_cast<lv_obj_t *>(lv_event_get_current_target(e));
    if (!self || !tgt || !self->rendered_tab_matches()) return;
    const uintptr_t packed = reinterpret_cast<uintptr_t>(lv_obj_get_user_data(tgt));
    if (self->tab_ == Tab::Recent) {
        self->play_online_from(ActiveList::Recent, static_cast<int>(packed));
    } else if (self->tab_ == Tab::Offline) {
        self->play_offline_index(static_cast<int>(packed));
    } else if (self->pl_src_ == PlaylistSource::Daily) {
        self->play_online_from(ActiveList::Daily, static_cast<int>(packed));
    } else if (self->pl_src_ == PlaylistSource::PlaylistTracks) {
        self->play_online_from(ActiveList::Playlist, static_cast<int>(packed));
    } else {
        self->play_online_from(ActiveList::Liked, static_cast<int>(packed));
    }
}

void ScreenNetease::on_list_dl_click(lv_event_t *e)
{
    if (!Display::get_instance().is_click_allowed()) return;
    auto *self = static_cast<ScreenNetease *>(lv_event_get_user_data(e));
    auto *tgt = static_cast<lv_obj_t *>(lv_event_get_current_target(e));
    if (!self || !tgt || !self->rendered_tab_matches()) return;
    const int idx = static_cast<int>(reinterpret_cast<uintptr_t>(lv_obj_get_user_data(tgt)));
    const auto &vec = self->tab_ == Tab::Recent ? self->recent_plays_
                    : (self->pl_src_ == PlaylistSource::Daily) ? self->daily_songs_
                    : (self->pl_src_ == PlaylistSource::PlaylistTracks ? self->pl_tracks_ : self->liked_songs_);
    if (idx >= 0 && idx < static_cast<int>(vec.size())) {
        self->download_or_promote_song(vec[idx]);
    }
}

void ScreenNetease::on_liked_track_hold(lv_event_t *e)
{
    auto *self = static_cast<ScreenNetease *>(lv_event_get_user_data(e));
    auto *row = static_cast<lv_obj_t *>(lv_event_get_current_target(e));
    if (!self || !row || self->song_actions_ || !self->rendered_tab_matches() ||
            !Display::get_instance().is_click_allowed()) return;
    const auto index = reinterpret_cast<uintptr_t>(lv_obj_get_user_data(row));
    const auto &songs = self->pl_src_ == PlaylistSource::Daily ? self->daily_songs_ : self->liked_songs_;
    if (index < songs.size()) self->show_song_actions(songs[index]);
}

void ScreenNetease::on_queue_track_click(lv_event_t *e)
{
    auto *self = static_cast<ScreenNetease *>(lv_event_get_user_data(e));
    auto *row = static_cast<lv_obj_t *>(lv_event_get_current_target(e));
    if (!self || !row || !self->rendered_tab_matches() || !Display::get_instance().is_click_allowed()) return;
    const auto index = reinterpret_cast<intptr_t>(lv_obj_get_user_data(row));
    if (index < 0) {
        self->play_queued_song(static_cast<size_t>(-index - 1));
    } else if (self->active_is_online_ && (!self->playing_queued_song_ || self->pre_queue_online_)) {
        if (self->active_songs_.empty()) {
            self->play_online_from(ActiveList::Liked, static_cast<int>(index));
            return;
        }
        if (index >= static_cast<intptr_t>(self->active_songs_.size())) return;
        self->playing_queued_song_ = false;
        self->active_idx_ = static_cast<int>(index);
        self->current_liked_global_idx_ = self->voice_liked_total_ > 0 ? self->voice_liked_offset_ + self->active_idx_ : -1;
        self->current_online_ = self->active_songs_[index];
        self->save_playback_queue();
        self->resolve_and_play(self->current_online_);
    } else if (self->current_local_.url.empty() && !self->liked_songs_.empty()) {
        self->play_online_from(ActiveList::Liked, static_cast<int>(index));
    } else {
        self->play_offline_index(static_cast<int>(index));
    }
}

void ScreenNetease::on_playlist_click(lv_event_t *e)
{
    if (!Display::get_instance().is_click_allowed()) return;
    auto *self = static_cast<ScreenNetease *>(lv_event_get_user_data(e));
    auto *tgt = static_cast<lv_obj_t *>(lv_event_get_current_target(e));
    if (!self || !tgt || !self->rendered_tab_matches()) return;
    const int idx = static_cast<int>(reinterpret_cast<uintptr_t>(lv_obj_get_user_data(tgt)));
    const bool charts = self->tab_ == Tab::Charts;
    const auto &lists = charts ? self->charts_ : self->user_playlists_;
    if (idx < 0 || idx >= static_cast<int>(lists.size())) return;
    self->playlist_from_charts_ = charts;
    self->tab_ = Tab::Playlist;
    self->pl_src_ = PlaylistSource::PlaylistTracks;
    self->load_playlist_tracks(lists[idx].id, lists[idx].name, 0, false);
}

void ScreenNetease::on_search_track_click(lv_event_t *e)
{
    if (!Display::get_instance().is_click_allowed()) return;
    auto *self = static_cast<ScreenNetease *>(lv_event_get_user_data(e));
    auto *tgt = static_cast<lv_obj_t *>(lv_event_get_current_target(e));
    if (!self || !tgt) return;
    const int idx = static_cast<int>(reinterpret_cast<uintptr_t>(lv_obj_get_user_data(tgt)));
    self->play_online_from(ActiveList::Search, idx);
}

void ScreenNetease::on_search_dl_click(lv_event_t *e)
{
    if (!Display::get_instance().is_click_allowed()) return;
    auto *self = static_cast<ScreenNetease *>(lv_event_get_user_data(e));
    auto *tgt = static_cast<lv_obj_t *>(lv_event_get_current_target(e));
    if (!self || !tgt) return;
    const int idx = static_cast<int>(reinterpret_cast<uintptr_t>(lv_obj_get_user_data(tgt)));
    if (idx >= 0 && idx < static_cast<int>(self->search_songs_.size())) {
        self->download_or_promote_song(self->search_songs_[idx]);
    }
}

void ScreenNetease::on_recent_click(lv_event_t *e)
{
    if (!Display::get_instance().is_click_allowed()) return;
    auto *self = static_cast<ScreenNetease *>(lv_event_get_user_data(e));
    auto *tgt = static_cast<lv_obj_t *>(lv_event_get_current_target(e));
    if (!self || !tgt) return;
    const int idx = static_cast<int>(reinterpret_cast<uintptr_t>(lv_obj_get_user_data(tgt)));
    if (idx >= 0 && idx < static_cast<int>(self->recent_searches_.size())) {
        self->search_return_view_ = View::Menu;
        self->start_online_search(self->recent_searches_[idx]);
    }
}

void ScreenNetease::on_lyric_line_click(lv_event_t *e)
{
    if (!Display::get_instance().is_click_allowed()) return;
    auto *self = static_cast<ScreenNetease *>(lv_event_get_user_data(e));
    auto *tgt = static_cast<lv_obj_t *>(lv_event_get_current_target(e));
    if (!self || !tgt || !self->lyric_synced_ || !self->can_seek_current_track()) return;
    const int idx = static_cast<int>(reinterpret_cast<uintptr_t>(lv_obj_get_user_data(tgt)));
    if (idx < 0 || idx >= static_cast<int>(self->lyrics_.size())) return;
    const uint32_t target_ms = std::min(self->lyrics_[idx].time_ms, self->local_duration_ms_);
    self->local_elapsed_ms_ = target_ms;
    self->set_elapsed_anchor(target_ms, self->play_state_ == 1 && !self->buffering_);
    self->seek_guard_until_us_ = esp_timer_get_time() + 700000LL;
    self->lyrics_manual_scroll_until_us_ = 0;
    self->sync_active_lyric_line();
    self->update_player_progress();
    GeneralServices::seek_playback(target_ms, self->local_duration_ms_);
}

void ScreenNetease::build_ui()
{
    root_ = lv_obj_create(nullptr);
    lv_obj_remove_style_all(root_);
    lv_obj_set_size(root_, 360, 360);
    lv_obj_set_style_bg_color(root_, col(kBg), 0);
    lv_obj_set_style_bg_opa(root_, LV_OPA_COVER, 0);
    lv_obj_remove_flag(root_, LV_OBJ_FLAG_SCROLLABLE);

    build_player_view();
    build_lyrics_view();
    build_menu_view();
    build_search_results_view();
    build_handwriting_view();
    build_pinyin_view();
    build_qr_view();
    build_vol_overlay();
    build_more_overlay();
    build_toast_overlay();
    motion_disc_ = make_panel_clip(0);
    lv_obj_set_style_radius(motion_disc_, LV_RADIUS_CIRCLE, 0);
    apply_theme_styles();
}

void ScreenNetease::build_player_view()
{
    player_clip_ = make_panel_clip(kPlayerBaseColor);
    player_view_ = lv_obj_create(player_clip_);
    lv_obj_remove_style_all(player_view_);
    lv_obj_set_size(player_view_, kPlayerEdge, kPlayerEdge);
    lv_obj_set_style_bg_color(player_view_, col(kPlayerBaseColor), 0);
    lv_obj_set_style_bg_opa(player_view_, LV_OPA_COVER, 0);
    lv_obj_remove_flag(player_view_, LV_OBJ_FLAG_SCROLLABLE);
    if (const auto *bg_dsc = ensure_player_background()) {
        auto *background = lv_image_create(player_view_);
        lv_image_set_src(background, bg_dsc);
        lv_obj_remove_flag(background, LV_OBJ_FLAG_CLICKABLE);
        lv_obj_remove_flag(background, LV_OBJ_FLAG_SCROLLABLE);
    }

    p_title_lbl_ = lv_label_create(player_view_);
    lv_obj_set_style_text_font(p_title_lbl_, &font_ui_20, 0);
    lv_obj_set_style_text_color(p_title_lbl_, col(kText), 0);
    lv_obj_set_style_text_align(p_title_lbl_, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_set_width(p_title_lbl_, 264);
    lv_label_set_long_mode(p_title_lbl_, LV_LABEL_LONG_DOT);
    lv_obj_align(p_title_lbl_, LV_ALIGN_TOP_MID, 0, 75);

    p_artist_lbl_ = lv_label_create(player_view_);
    lv_obj_set_style_text_font(p_artist_lbl_, &font_ui_14, 0);
    lv_obj_set_style_text_color(p_artist_lbl_, col(kSub), 0);
    lv_obj_set_style_text_align(p_artist_lbl_, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_set_width(p_artist_lbl_, 216);
    lv_label_set_long_mode(p_artist_lbl_, LV_LABEL_LONG_DOT);
    lv_obj_align(p_artist_lbl_, LV_ALIGN_TOP_MID, 0, 115);

    p_badge_lbl_ = watch_ui::create_lyric_line(player_view_, 232, &font_ui_14);
    lv_obj_set_style_text_color(p_badge_lbl_, col(kSub), 0);
    lv_obj_align(p_badge_lbl_, LV_ALIGN_TOP_MID, 0, 241);
    lv_obj_add_flag(p_badge_lbl_, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_set_ext_click_area(p_badge_lbl_, 6);
    lv_obj_set_user_data(p_badge_lbl_, reinterpret_cast<void *>(static_cast<uintptr_t>(BtnAct::OpenLyrics)));
    lv_obj_add_event_cb(p_badge_lbl_, on_ui_btn, LV_EVENT_SHORT_CLICKED, this);

    prev_btn_ = make_clean_btn(player_view_, WI_PREV, kBg, kSurfHi, kText, &font_icons_28,
                               52, 52, on_ui_btn, this, BtnAct::Prev);
    lv_obj_set_pos(prev_btn_, 59, 157);
    lv_obj_set_style_bg_opa(prev_btn_, LV_OPA_TRANSP, 0);
    playback_ring_ = lv_arc_create(player_view_);
    lv_obj_set_size(playback_ring_, 326, 326);
    lv_obj_center(playback_ring_);
    lv_obj_move_to_index(playback_ring_, 1);
    lv_arc_set_bg_angles(playback_ring_, 0, 212);
    lv_arc_set_rotation(playback_ring_, 164);
    lv_arc_set_range(playback_ring_, 0, 1000);
    lv_arc_set_value(playback_ring_, 0);
    lv_obj_set_style_arc_width(playback_ring_, 5, LV_PART_MAIN);
    lv_obj_set_style_arc_width(playback_ring_, 5, LV_PART_INDICATOR);
    lv_obj_set_style_arc_color(playback_ring_, col(kBorder), LV_PART_MAIN);
    lv_obj_set_style_arc_color(playback_ring_, col(0xEE2949), LV_PART_INDICATOR);
    lv_obj_set_style_arc_rounded(playback_ring_, true, LV_PART_MAIN);
    lv_obj_set_style_arc_rounded(playback_ring_, true, LV_PART_INDICATOR);
    lv_obj_remove_style(playback_ring_, nullptr, LV_PART_KNOB);
    lv_obj_remove_flag(playback_ring_, LV_OBJ_FLAG_CLICKABLE);
    auto *play = make_clean_btn(player_view_, WI_PLAY, kNeRed, kNeRedPress, kText, &font_icons_28,
                                82, 82, on_ui_btn, this, BtnAct::PlayPause, &play_btn_lbl_);
    lv_obj_set_pos(play, 139, 143);
    next_btn_ = make_clean_btn(player_view_, WI_NEXT, kBg, kSurfHi, kText, &font_icons_28,
                               52, 52, on_ui_btn, this, BtnAct::Next);
    lv_obj_set_pos(next_btn_, 249, 157);
    lv_obj_set_style_bg_opa(next_btn_, LV_OPA_TRANSP, 0);

    /* Crimson Seekable Progress Bar */
    progress_bar_ = lv_slider_create(player_view_);
    lv_obj_set_size(progress_bar_, 160, 9);
    lv_obj_set_pos(progress_bar_, 100, 316);
    lv_slider_set_range(progress_bar_, 0, 1000);
    lv_slider_set_value(progress_bar_, 0, LV_ANIM_OFF);
    lv_obj_set_ext_click_area(progress_bar_, 10);
    lv_obj_set_style_bg_color(progress_bar_, col(kTrackBg), LV_PART_MAIN);
    lv_obj_set_style_bg_opa(progress_bar_, LV_OPA_COVER, LV_PART_MAIN);
    lv_obj_set_style_radius(progress_bar_, 3, LV_PART_MAIN);
    lv_obj_set_style_bg_color(progress_bar_, col(kNeRed), LV_PART_INDICATOR);
    lv_obj_set_style_bg_opa(progress_bar_, LV_OPA_COVER, LV_PART_INDICATOR);
    lv_obj_set_style_radius(progress_bar_, 3, LV_PART_INDICATOR);
    lv_obj_set_style_bg_color(progress_bar_, col(kNeRed), LV_PART_KNOB);
    lv_obj_set_style_border_width(progress_bar_, 2, LV_PART_KNOB);
    lv_obj_set_style_border_color(progress_bar_, col(kNeCrimson), LV_PART_KNOB);
    lv_obj_set_style_pad_all(progress_bar_, 3, LV_PART_KNOB);
    lv_obj_add_event_cb(progress_bar_, [](lv_event_t *e) {
        auto *self = static_cast<ScreenNetease *>(lv_event_get_user_data(e));
        auto *sl = static_cast<lv_obj_t *>(lv_event_get_target(e));
        if (!self || !sl || !self->can_seek_current_track()) return;
        const auto code = lv_event_get_code(e);
        if (code == LV_EVENT_PRESSED) {
            self->progress_dragging_ = true;
        } else if (code == LV_EVENT_RELEASED || code == LV_EVENT_PRESS_LOST) {
            if (!self->progress_dragging_) return;
            self->progress_dragging_ = false;
            if (code == LV_EVENT_PRESS_LOST) {
                self->update_player_progress();
                return;
            }
            const int v = std::clamp<int>(lv_slider_get_value(sl), 0, 1000);
            const uint32_t target_ms = static_cast<uint32_t>(
                (static_cast<uint64_t>(v) * self->local_duration_ms_) / 1000ULL);
            self->local_elapsed_ms_ = target_ms;
            self->set_elapsed_anchor(target_ms, self->play_state_ == 1 && !self->buffering_);
            self->seek_guard_until_us_ = esp_timer_get_time() + 700000LL;
            self->update_player_progress();
            self->sync_active_lyric_line();
            GeneralServices::seek_playback(target_ms, self->local_duration_ms_);
        }
    }, LV_EVENT_ALL, this);

    like_btn_ = make_clean_btn(player_view_, nullptr, kBg, kSurface, kText, &font_ui_14,
                               44, 44, on_ui_btn, this, BtnAct::ToggleLike);
    lv_obj_set_pos(like_btn_, 158, 270);
    lv_obj_set_ext_click_area(like_btn_, 6);

    lv_obj_set_style_bg_opa(like_btn_, LV_OPA_TRANSP, 0);
    heart_buf_ = static_cast<lv_color32_t *>(
        heap_caps_malloc(2 * kHeartW * kHeartH * sizeof(lv_color32_t), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
    like_img_ = lv_image_create(like_btn_);
    lv_obj_set_size(like_img_, kHeartW, kHeartH);
    lv_obj_center(like_img_);
    lv_obj_remove_flag(like_img_, LV_OBJ_FLAG_CLICKABLE);
    if (heart_buf_) {
        for (int i = 0; i < 2; ++i) {
            auto *pixels = heart_buf_ + i * kHeartW * kHeartH;
            auto &dsc = heart_dsc_[i];
            dsc = {};
            dsc.header.magic = LV_IMAGE_HEADER_MAGIC;
            dsc.header.cf = LV_COLOR_FORMAT_ARGB8888;
            dsc.header.w = kHeartW;
            dsc.header.h = kHeartH;
            dsc.header.stride = kHeartW * sizeof(lv_color32_t);
            dsc.data_size = kHeartW * kHeartH * sizeof(lv_color32_t);
            dsc.data = reinterpret_cast<const uint8_t *>(pixels);
            draw_heart(pixels, i != 0);
        }
        heart_drawn_valid_ = true;
        heart_drawn_liked_ = false;
        lv_image_set_src(like_img_, &heart_dsc_[0]);
    }

    vol_btn_ = make_clean_btn(player_view_, WI_SOUND, kBg, kSurface, kText, &font_icons_28,
                              44, 44, on_ui_btn, this, BtnAct::VolOpen);
    lv_obj_set_pos(vol_btn_, 72, 270);

    more_btn_ = make_clean_btn(player_view_, nullptr, kBg, kSurface, kText, &font_ui_14,
                               44, 44, on_ui_btn, this, BtnAct::MoreOpen);
    lv_obj_set_pos(more_btn_, 244, 270);
    lv_obj_set_ext_click_area(more_btn_, 6);
    for (int i = 0; i < 3; ++i) {
        lv_obj_t *dot = lv_obj_create(more_btn_);
        lv_obj_remove_style_all(dot);
        lv_obj_set_size(dot, 4, 4);
        lv_obj_set_style_radius(dot, LV_RADIUS_CIRCLE, 0);
        lv_obj_set_style_bg_color(dot, col(kText), 0);
        lv_obj_set_style_bg_opa(dot, LV_OPA_COVER, 0);
        lv_obj_align(dot, LV_ALIGN_CENTER, (i - 1) * 7, 0);
        lv_obj_remove_flag(dot, LV_OBJ_FLAG_CLICKABLE);
    }

    auto *grab = make_clean_btn(player_view_, nullptr, kBg, kBg, kText, &font_ui_14,
                                46, 22, on_ui_btn, this, BtnAct::OpenMenu);
    lv_obj_set_pos(grab, 157, 331);
    lv_obj_set_style_bg_opa(grab, LV_OPA_TRANSP, 0);
    auto *bar = watch_ui::create_grab_bar(grab, 11);
    lv_obj_set_width(bar, 26);
    lv_obj_set_style_bg_color(bar, col(0xB2A0C0), 0);
    lv_obj_center(bar);

}

void ScreenNetease::build_lyrics_view()
{
    lyrics_clip_ = make_panel_clip(0);
    lyrics_view_ = lv_obj_create(lyrics_clip_);
    lv_obj_remove_style_all(lyrics_view_);
    lv_obj_set_size(lyrics_view_, 360, 360);
    lv_obj_set_style_bg_color(lyrics_view_, lv_color_black(), 0);
    lv_obj_set_style_bg_opa(lyrics_view_, LV_OPA_COVER, 0);
    lv_obj_remove_flag(lyrics_view_, LV_OBJ_FLAG_SCROLLABLE);

    center_heading(lyrics_view_, "歌词", 44);
    auto *back = make_clean_btn(lyrics_view_, WI_BACK, 0, kSurfHi, kNeCrimson, &font_icons,
                                38, 38, on_ui_btn, this, BtnAct::Back);
    lv_obj_set_pos(back, 75, 35);
    lyrics_hdr_lbl_ = lv_label_create(lyrics_view_);
    lv_obj_set_style_text_font(lyrics_hdr_lbl_, &font_ui_14, 0);
    lv_obj_set_style_text_color(lyrics_hdr_lbl_, col(kSub), 0);
    lv_obj_set_width(lyrics_hdr_lbl_, 172);
    lv_label_set_long_mode(lyrics_hdr_lbl_, LV_LABEL_LONG_DOT);
    lv_obj_set_style_text_align(lyrics_hdr_lbl_, LV_TEXT_ALIGN_CENTER, 0);
    lv_label_set_text(lyrics_hdr_lbl_, "歌词");
    lv_obj_align(lyrics_hdr_lbl_, LV_ALIGN_TOP_MID, 0, 69);

    lyrics_scroll_ = lv_obj_create(lyrics_view_);
    lv_obj_remove_style_all(lyrics_scroll_);
    lv_obj_set_size(lyrics_scroll_, 280, kLyricViewport);
    lv_obj_set_pos(lyrics_scroll_, 40, (360 - kLyricViewport) / 2);
    lv_obj_set_scroll_dir(lyrics_scroll_, LV_DIR_VER);
    lv_obj_set_scrollbar_mode(lyrics_scroll_, LV_SCROLLBAR_MODE_OFF);
    lyric_spacer_ = lv_obj_create(lyrics_scroll_);
    lv_obj_remove_style_all(lyric_spacer_);
    lv_obj_set_size(lyric_spacer_, 1, kLyricViewport);
    lv_obj_remove_flag(lyric_spacer_, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_remove_flag(lyric_spacer_, LV_OBJ_FLAG_SCROLLABLE);
    for (size_t i = 0; i < std::size(lyric_rows_); ++i) {
        auto *row = lyric_rows_[i] = lv_obj_create(lyrics_scroll_);
        lv_obj_remove_style_all(row);
        lv_obj_set_size(row, 280, kLyricPitch);
        lv_obj_remove_flag(row, LV_OBJ_FLAG_CLICKABLE);
        lv_obj_remove_flag(row, LV_OBJ_FLAG_SCROLLABLE);
        lv_obj_add_flag(row, LV_OBJ_FLAG_HIDDEN);
        auto *label = lyric_labels_[i] = lv_label_create(row);
        lv_obj_set_width(label, kLyricTextWidth);
        lv_label_set_long_mode(label, LV_LABEL_LONG_DOT);
        lv_obj_set_style_text_align(label, LV_TEXT_ALIGN_CENTER, 0);
        lv_obj_center(label);
        lv_obj_add_event_cb(label, on_lyric_line_click, LV_EVENT_SHORT_CLICKED, this);
    }
    lv_obj_add_event_cb(lyrics_scroll_, [](lv_event_t *e) {
        auto *self = static_cast<ScreenNetease *>(lv_event_get_user_data(e));
        if (!self) return;
        const auto code = lv_event_get_code(e);
        auto *input = lv_indev_active();
        if (input && lv_indev_get_scroll_obj(input) == self->lyrics_scroll_ &&
                (code == LV_EVENT_SCROLL_BEGIN || code == LV_EVENT_SCROLL)) {
            self->lyrics_manual_scroll_until_us_ = esp_timer_get_time() + 4000000LL;
            self->lyric_target_y_ = -1;
        }
        if (code == LV_EVENT_SCROLL) self->update_visible_lyrics();
    }, LV_EVENT_ALL, this);

    lyrics_empty_lbl_ = lv_label_create(lyrics_view_);
    lv_obj_set_style_text_font(lyrics_empty_lbl_, &font_ui_14, 0);
    lv_obj_set_style_text_color(lyrics_empty_lbl_, col(kDim), 0);
    lv_obj_set_width(lyrics_empty_lbl_, 200);
    lv_obj_set_style_text_align(lyrics_empty_lbl_, LV_TEXT_ALIGN_CENTER, 0);
    lv_label_set_text(lyrics_empty_lbl_, "暂无歌词");
    lv_obj_center(lyrics_empty_lbl_);

    auto *play = make_clean_btn(lyrics_view_, WI_PLAY, kNeRed, kNeRedPress, kText, &font_icons,
                                36, 36, on_ui_btn, this, BtnAct::PlayPause, &lyric_play_lbl_, 18);
    lv_obj_set_pos(play, 104, 278);
    lyric_time_lbl_ = lv_label_create(lyrics_view_);
    lv_obj_set_style_text_font(lyric_time_lbl_, &font_ui_14, 0);
    lv_obj_set_style_text_color(lyric_time_lbl_, col(kDim), 0);
    lv_obj_set_width(lyric_time_lbl_, 116);
    lv_obj_set_style_text_align(lyric_time_lbl_, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_set_pos(lyric_time_lbl_, 144, 287);

}

void ScreenNetease::build_menu_view()
{
    menu_view_ = lv_obj_create(root_);
    lv_obj_remove_style_all(menu_view_);
    lv_obj_set_size(menu_view_, 360, 360);
    lv_obj_set_style_bg_color(menu_view_, col(kBg), 0);
    lv_obj_set_style_bg_opa(menu_view_, LV_OPA_COVER, 0);
    lv_obj_remove_flag(menu_view_, LV_OBJ_FLAG_SCROLLABLE);

    auto *back = make_clean_btn(menu_view_, WI_BACK, kSurface, kSurfHi, kText, &font_icons,
                                34, 34, on_ui_btn, this, BtnAct::Back);
    lv_obj_set_pos(back, 75, 40);
    menu_heading_ = center_heading(menu_view_, "音乐库", 46);

    list_container_ = lv_obj_create(menu_view_);
    lv_obj_remove_style_all(list_container_);
    lv_obj_set_size(list_container_, 246, 218);
    lv_obj_set_pos(list_container_, 57, 82);
    lv_obj_set_scroll_dir(list_container_, LV_DIR_VER);
    lv_obj_set_scrollbar_mode(list_container_, LV_SCROLLBAR_MODE_ACTIVE);
    lv_obj_set_flex_flow(list_container_, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_flex_align(list_container_, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    lv_obj_set_style_pad_top(list_container_, 4, 0);
    lv_obj_set_style_pad_bottom(list_container_, 20, 0);
    lv_obj_set_style_pad_row(list_container_, 8, 0);
    lv_obj_add_event_cb(list_container_, [](lv_event_t *e) {
        auto *self = static_cast<ScreenNetease *>(lv_event_get_user_data(e));
        netease_trace::mark(netease_trace::Step::ScrollEnd, static_cast<int>(self->tab_));
        if (!self->rebuild_after_scroll_) return;
        self->rebuild_after_scroll_ = false;
        self->rebuild_active_tab();
    }, LV_EVENT_SCROLL_END, this);

    now_pill_ = make_clean_btn(menu_view_, nullptr, kPlayingRow, kSurfHi, kText, &font_ui_14,
                               164, 32, on_ui_btn, this, BtnAct::OpenPlayer, nullptr, 16);
    lv_obj_set_style_border_width(now_pill_, 1, 0);
    lv_obj_set_style_border_color(now_pill_, col(0x611321), 0);
    lv_obj_set_pos(now_pill_, 98, 298);

    now_pill_dot_ = lv_obj_create(now_pill_);
    lv_obj_remove_style_all(now_pill_dot_);
    lv_obj_set_size(now_pill_dot_, 8, 8);
    lv_obj_set_style_radius(now_pill_dot_, LV_RADIUS_CIRCLE, 0);
    lv_obj_set_style_bg_color(now_pill_dot_, col(kNeRed), 0);
    lv_obj_set_style_bg_opa(now_pill_dot_, LV_OPA_COVER, 0);
    lv_obj_align(now_pill_dot_, LV_ALIGN_LEFT_MID, 12, 0);
    lv_obj_remove_flag(now_pill_dot_, LV_OBJ_FLAG_CLICKABLE);

    now_pill_lbl_ = lv_label_create(now_pill_);
    lv_obj_set_style_text_font(now_pill_lbl_, &font_ui_14, 0);
    lv_obj_set_style_text_color(now_pill_lbl_, col(kText), 0);
    lv_obj_set_width(now_pill_lbl_, 126);
    lv_label_set_long_mode(now_pill_lbl_, LV_LABEL_LONG_SCROLL_CIRCULAR);
    lv_label_set_text(now_pill_lbl_, "正在播放");
    lv_obj_align(now_pill_lbl_, LV_ALIGN_LEFT_MID, 26, 0);
    lv_obj_add_flag(now_pill_, LV_OBJ_FLAG_HIDDEN);

    liked_meta_ = lv_label_create(menu_view_);
    lv_obj_set_style_text_font(liked_meta_, &font_ui_14, 0);
    lv_obj_set_style_text_color(liked_meta_, col(kDim), 0);
    lv_obj_align(liked_meta_, LV_ALIGN_TOP_MID, 0, 77);
    lv_obj_add_flag(liked_meta_, LV_OBJ_FLAG_HIDDEN);

    liked_nav_ = lv_obj_create(menu_view_);
    lv_obj_remove_style_all(liked_nav_);
    lv_obj_remove_flag(liked_nav_, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_size(liked_nav_, 172, 40);
    lv_obj_align(liked_nav_, LV_ALIGN_TOP_MID, 0, 279);
    liked_prev_ = make_clean_btn(liked_nav_, WI_BACK, kBg, kSurfHi, kText, &font_icons,
                                 38, 38, on_ui_btn, this, BtnAct::PrevLiked);
    liked_next_ = make_clean_btn(liked_nav_, WI_CHEV_R, kBg, kSurfHi, kText, &font_icons,
                                 38, 38, on_ui_btn, this, BtnAct::LoadMoreLiked);
    lv_obj_align(liked_prev_, LV_ALIGN_LEFT_MID, 0, 0);
    lv_obj_align(liked_next_, LV_ALIGN_RIGHT_MID, 0, 0);
    liked_page_lbl_ = lv_label_create(liked_nav_);
    lv_obj_set_style_text_font(liked_page_lbl_, &font_ui_14, 0);
    lv_obj_set_style_text_color(liked_page_lbl_, col(kDim), 0);
    lv_obj_center(liked_page_lbl_);
    lv_obj_add_flag(liked_nav_, LV_OBJ_FLAG_HIDDEN);
}

void ScreenNetease::build_search_results_view()
{
    search_res_view_ = lv_obj_create(root_);
    lv_obj_remove_style_all(search_res_view_);
    lv_obj_set_size(search_res_view_, 360, 360);
    lv_obj_set_style_bg_color(search_res_view_, col(kBg), 0);
    lv_obj_set_style_bg_opa(search_res_view_, LV_OPA_COVER, 0);
    lv_obj_remove_flag(search_res_view_, LV_OBJ_FLAG_SCROLLABLE);

    lv_obj_t *back = make_clean_btn(search_res_view_, WI_BACK, kSurface, kSurfHi, kText, &font_icons,
                                    34, 34, on_ui_btn, this, BtnAct::Back);
    lv_obj_set_pos(back, 74, 42);

    search_res_hdr_lbl_ = center_heading(search_res_view_, "搜索结果", 46);

    search_res_list_ = lv_obj_create(search_res_view_);
    lv_obj_remove_style_all(search_res_list_);
    lv_obj_set_size(search_res_list_, 246, 224);
    lv_obj_set_pos(search_res_list_, 57, 76);
    lv_obj_set_scroll_dir(search_res_list_, LV_DIR_VER);
    lv_obj_set_scrollbar_mode(search_res_list_, LV_SCROLLBAR_MODE_OFF);
    lv_obj_set_flex_flow(search_res_list_, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_flex_align(search_res_list_, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    lv_obj_set_style_pad_top(search_res_list_, 4, 0);
    lv_obj_set_style_pad_bottom(search_res_list_, 18, 0);
    lv_obj_set_style_pad_row(search_res_list_, 8, 0);

    lv_obj_add_flag(search_res_view_, LV_OBJ_FLAG_HIDDEN);
}

void ScreenNetease::build_handwriting_view()
{
    hw_view_ = lv_obj_create(root_);
    lv_obj_remove_style_all(hw_view_);
    lv_obj_set_size(hw_view_, 360, 360);
    lv_obj_set_style_bg_color(hw_view_, col(kBg), 0);
    lv_obj_set_style_bg_opa(hw_view_, LV_OPA_COVER, 0);
    lv_obj_remove_flag(hw_view_, LV_OBJ_FLAG_SCROLLABLE);

    lv_obj_t *ttl = lv_label_create(hw_view_);
    lv_obj_set_style_text_font(ttl, &font_ui_14, 0);
    lv_obj_set_style_text_color(ttl, col(kSub), 0);
    lv_label_set_text(ttl, "手写搜歌");
    lv_obj_align(ttl, LV_ALIGN_TOP_MID, 0, 18);

    lv_obj_t *back = make_clean_btn(hw_view_, "返回", kSurfHi, kBorder, kText, &font_ui_14,
                                    44, 30, on_ui_btn, this, BtnAct::Back, nullptr, 15);
    lv_obj_set_pos(back, 68, 42);

    lv_obj_t *qbox = lv_obj_create(hw_view_);
    watch_ui::style_card(qbox, kSurface, 15, kBorder);
    lv_obj_set_size(qbox, 128, 30);
    lv_obj_set_pos(qbox, 116, 42);
    hw_query_lbl_ = lv_label_create(qbox);
    lv_obj_set_style_text_font(hw_query_lbl_, &font_ui_14, 0);
    lv_obj_set_style_text_color(hw_query_lbl_, col(kSub), 0);
    lv_obj_set_width(hw_query_lbl_, 112);
    lv_label_set_long_mode(hw_query_lbl_, LV_LABEL_LONG_SCROLL_CIRCULAR);
    lv_obj_set_style_text_align(hw_query_lbl_, LV_TEXT_ALIGN_CENTER, 0);
    lv_label_set_text(hw_query_lbl_, "手写输入歌名");
    lv_obj_center(hw_query_lbl_);

    lv_obj_t *go = make_clean_btn(hw_view_, WI_SEARCH, kNeRed, kNeRedPress, kText, &font_icons,
                                  44, 30, [](lv_event_t *e) {
        if (!Display::get_instance().is_click_allowed()) return;
        auto *self = static_cast<ScreenNetease *>(lv_event_get_user_data(e));
        if (!self) return;
        if (self->hw_auto_commit_ && !self->hw_candidates_[0].empty()) {
            self->input_query_ += self->hw_candidates_[0];
            self->clear_hw_pad();
            self->update_input_bars();
        }
        if (!self->input_query_.empty()) {
            self->search_return_view_ = View::HandwritingSearch;
            self->start_online_search(self->input_query_);
        }
    }, this, BtnAct::Back, nullptr, 15);
    lv_obj_set_pos(go, 248, 42);

    for (int i = 0; i < 4; ++i) {
        hw_cand_btns_[i] = make_clean_btn(hw_view_, "", kSurface, kSurfHi, kText, &font_ui_14,
                                          58, 28, [](lv_event_t *e) {
            if (!Display::get_instance().is_click_allowed()) return;
            auto *self = static_cast<ScreenNetease *>(lv_event_get_user_data(e));
            auto *btn = static_cast<lv_obj_t *>(lv_event_get_current_target(e));
            if (!self || !btn) return;
            for (int k = 0; k < 4; ++k) {
                if (self->hw_cand_btns_[k] == btn && !self->hw_candidates_[k].empty()) {
                    self->input_query_ += self->hw_candidates_[k];
                    self->clear_hw_pad();
                    self->update_input_bars();
                    break;
                }
            }
        }, this, BtnAct::Back, &hw_cand_lbls_[i], 14);
        lv_obj_set_pos(hw_cand_btns_[i], 55 + i * 64, 76);
        lv_obj_add_flag(hw_cand_btns_[i], LV_OBJ_FLAG_HIDDEN);
    }

    hw_hint_lbl_ = lv_label_create(hw_view_);
    lv_obj_set_style_text_font(hw_hint_lbl_, &font_ui_14, 0);
    lv_obj_set_style_text_color(hw_hint_lbl_, col(kDim), 0);
    lv_label_set_text(hw_hint_lbl_, "请在下方手写汉字");
    lv_obj_align(hw_hint_lbl_, LV_ALIGN_TOP_MID, 0, 81);

    lv_obj_t *pad_frame = lv_obj_create(hw_view_);
    watch_ui::style_card(pad_frame, 0x111116, 18, kBorder);
    lv_obj_set_size(pad_frame, kHwW, kHwH);
    lv_obj_set_pos(pad_frame, (360 - kHwW) / 2, 108);

    hw_pad_img_ = lv_image_create(pad_frame);
    lv_obj_set_size(hw_pad_img_, kHwW, kHwH);
    lv_obj_add_flag(hw_pad_img_, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_remove_flag(hw_pad_img_, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_add_event_cb(hw_pad_img_, [](lv_event_t *e) {
        auto *self = static_cast<ScreenNetease *>(lv_event_get_user_data(e));
        if (!self || !self->hw_buf_) return;
        const auto code = lv_event_get_code(e);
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
                if (self->hw_auto_commit_ && !self->hw_candidates_[0].empty()) {
                    self->input_query_ += self->hw_candidates_[0];
                    self->clear_hw_pad();
                    self->update_input_bars();
                }
                if (self->hw_recog_timer_) lv_timer_pause(self->hw_recog_timer_);
                self->hw_pen_down_ = true;
                self->hw_last_x_ = static_cast<int16_t>(x);
                self->hw_last_y_ = static_cast<int16_t>(y);
                self->hw_strokes_.push_back({{static_cast<int16_t>(x), static_cast<int16_t>(y)}});
                self->draw_hw_line(x, y, x, y);
            } else if (self->hw_pen_down_) {
                self->draw_hw_line(self->hw_last_x_, self->hw_last_y_, x, y);
                if (!self->hw_strokes_.empty()) {
                    auto &cur = self->hw_strokes_.back();
                    if ((std::abs(x - cur.back().first) + std::abs(y - cur.back().second)) >= 4 && cur.size() < 64) {
                        cur.push_back({static_cast<int16_t>(x), static_cast<int16_t>(y)});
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

    lv_obj_t *rw = make_clean_btn(hw_view_, "重写", kSurface, kSurfHi, kText, &font_ui_14,
                                  74, 34, [](lv_event_t *e) {
        if (!Display::get_instance().is_click_allowed()) return;
        if (auto *self = static_cast<ScreenNetease *>(lv_event_get_user_data(e))) self->clear_hw_pad();
    }, this, BtnAct::Back, nullptr, 17);
    lv_obj_set_pos(rw, 62, 256);

    lv_obj_t *bs = make_clean_btn(hw_view_, WI_BACKSP, kSurface, kSurfHi, kText, &font_icons,
                                  74, 34, [](lv_event_t *e) {
        if (!Display::get_instance().is_click_allowed()) return;
        auto *self = static_cast<ScreenNetease *>(lv_event_get_user_data(e));
        if (!self) return;
        if (!self->hw_strokes_.empty()) self->clear_hw_pad();
        else self->pop_query_utf8();
    }, this, BtnAct::Back, nullptr, 17);
    lv_obj_set_pos(bs, 143, 256);

    lv_obj_t *py = make_clean_btn(hw_view_, "拼音", kSurfHi, kBorder, kNeCrimson, &font_ui_14,
                                  74, 34, [](lv_event_t *e) {
        if (!Display::get_instance().is_click_allowed()) return;
        if (auto *self = static_cast<ScreenNetease *>(lv_event_get_user_data(e))) {
            self->py_return_view_ = View::HandwritingSearch;
            self->set_view(View::PinyinSearch, 16);
        }
    }, this, BtnAct::Back, nullptr, 17);
    lv_obj_set_pos(py, 224, 256);

    lv_obj_add_flag(hw_view_, LV_OBJ_FLAG_HIDDEN);
}

void ScreenNetease::build_pinyin_view()
{
    py_view_ = lv_obj_create(root_);
    lv_obj_remove_style_all(py_view_);
    lv_obj_set_size(py_view_, 360, 360);
    lv_obj_set_style_bg_color(py_view_, col(kBg), 0);
    lv_obj_set_style_bg_opa(py_view_, LV_OPA_COVER, 0);
    lv_obj_remove_flag(py_view_, LV_OBJ_FLAG_SCROLLABLE);

    lv_obj_t *ttl = lv_label_create(py_view_);
    lv_obj_set_style_text_font(ttl, &font_ui_14, 0);
    lv_obj_set_style_text_color(ttl, col(kSub), 0);
    lv_label_set_text(ttl, "拼音 / 英文搜歌");
    lv_obj_align(ttl, LV_ALIGN_TOP_MID, 0, 18);

    lv_obj_t *back = make_clean_btn(py_view_, "返回", kSurfHi, kBorder, kText, &font_ui_14,
                                    48, 30, on_ui_btn, this, BtnAct::Back, nullptr, 15);
    lv_obj_set_pos(back, 70, 42);

    lv_obj_t *qbox = lv_obj_create(py_view_);
    watch_ui::style_card(qbox, kSurface, 15, kNeRed);
    lv_obj_set_size(qbox, 166, 30);
    lv_obj_set_pos(qbox, 124, 42);
    py_query_lbl_ = lv_label_create(qbox);
    lv_obj_set_style_text_font(py_query_lbl_, &font_ui_14, 0);
    lv_obj_set_style_text_color(py_query_lbl_, col(kSub), 0);
    lv_obj_set_width(py_query_lbl_, 148);
    lv_label_set_long_mode(py_query_lbl_, LV_LABEL_LONG_SCROLL_CIRCULAR);
    lv_obj_set_style_text_align(py_query_lbl_, LV_TEXT_ALIGN_CENTER, 0);
    lv_label_set_text(py_query_lbl_, "输入拼音或歌名");
    lv_obj_center(py_query_lbl_);

    for (int i = 0; i < 5; ++i) {
        py_cand_btns_[i] = make_clean_btn(py_view_, "", kSurface, kSurfHi, kText, &font_ui_14,
                                          48, 28, [](lv_event_t *e) {
            if (!Display::get_instance().is_click_allowed()) return;
            auto *self = static_cast<ScreenNetease *>(lv_event_get_user_data(e));
            auto *btn = static_cast<lv_obj_t *>(lv_event_get_current_target(e));
            if (!self || !btn) return;
            for (int k = 0; k < 5; ++k) {
                if (self->py_cand_btns_[k] == btn && !self->py_candidates_[k].empty()) {
                    self->input_query_ += self->py_candidates_[k];
                    self->clear_pinyin_buffer();
                    self->update_input_bars();
                    break;
                }
            }
        }, this, BtnAct::Back, &py_cand_lbls_[i], 14);
        lv_obj_set_pos(py_cand_btns_[i], 50 + i * 53, 78);
        lv_obj_add_flag(py_cand_btns_[i], LV_OBJ_FLAG_HIDDEN);
    }

    py_hint_lbl_ = lv_label_create(py_view_);
    lv_obj_set_style_text_font(py_hint_lbl_, &font_ui_14, 0);
    lv_obj_set_style_text_color(py_hint_lbl_, col(kDim), 0);
    lv_label_set_text(py_hint_lbl_, "输入拼音选汉字，或直接搜英文");
    lv_obj_align(py_hint_lbl_, LV_ALIGN_TOP_MID, 0, 84);

    py_kb_.create(py_view_, 114, "搜索", {
        .on_char = [this](char c) {
            if (py_kb_.mode() == watch_ui::RoundKeyboard::Mode::Lower && c >= 'a' && c <= 'z') {
                if (kb_pinyin_.size() < 24) {
                    kb_pinyin_.push_back(c);
                    update_input_bars();
                    schedule_pinyin_query();
                }
            } else if (input_query_.size() < 48) {
                if (!kb_pinyin_.empty()) {
                    input_query_ += kb_pinyin_;
                    clear_pinyin_buffer();
                }
                input_query_.push_back(c);
                update_input_bars();
            }
        },
        .on_backspace = [this]() {
            if (!kb_pinyin_.empty()) {
                kb_pinyin_.pop_back();
                update_input_bars();
                if (kb_pinyin_.empty()) clear_pinyin_buffer();
                else schedule_pinyin_query();
            } else {
                pop_query_utf8();
            }
        },
        .on_confirm = [this]() {
            if (!kb_pinyin_.empty()) {
                input_query_ += kb_pinyin_;
                clear_pinyin_buffer();
                update_input_bars();
            }
            if (!input_query_.empty()) {
                search_return_view_ = View::PinyinSearch;
                start_online_search(input_query_);
            }
        },
    });

    lv_obj_add_flag(py_view_, LV_OBJ_FLAG_HIDDEN);
}

void ScreenNetease::build_qr_view()
{
    qr_view_ = lv_obj_create(root_);
    lv_obj_remove_style_all(qr_view_);
    lv_obj_set_size(qr_view_, 360, 360);
    lv_obj_set_style_bg_color(qr_view_, col(kBg), 0);
    lv_obj_set_style_bg_opa(qr_view_, LV_OPA_COVER, 0);
    lv_obj_remove_flag(qr_view_, LV_OBJ_FLAG_SCROLLABLE);

    lv_obj_t *ttl = lv_label_create(qr_view_);
    lv_obj_set_style_text_font(ttl, &font_ui_20, 0);
    lv_obj_set_style_text_color(ttl, col(kText), 0);
    lv_label_set_text(ttl, "网易云扫码登录");
    lv_obj_align(ttl, LV_ALIGN_TOP_MID, 0, 26);

    qr_card_ = lv_obj_create(qr_view_);
    watch_ui::style_card(qr_card_, 0xFFFFFF, 16, 0);
    lv_obj_set_size(qr_card_, 156, 156);
    lv_obj_align(qr_card_, LV_ALIGN_TOP_MID, 0, 62);

    qr_status_lbl_ = lv_label_create(qr_view_);
    lv_obj_set_style_text_font(qr_status_lbl_, &font_ui_14, 0);
    lv_obj_set_style_text_color(qr_status_lbl_, col(kSub), 0);
    lv_obj_set_width(qr_status_lbl_, 220);
    lv_obj_set_style_text_align(qr_status_lbl_, LV_TEXT_ALIGN_CENTER, 0);
    lv_label_set_text(qr_status_lbl_, "正在获取二维码...");
    lv_obj_align(qr_status_lbl_, LV_ALIGN_TOP_MID, 0, 226);

    qr_refresh_btn_ = make_clean_btn(qr_view_, "刷新", kSurface, kSurfHi, kText, &font_ui_14,
                                     86, 36, on_ui_btn, this, BtnAct::StartQr, nullptr, 18);
    lv_obj_set_pos(qr_refresh_btn_, 88, 266);

    lv_obj_t *back = make_clean_btn(qr_view_, "返回", kSurfHi, kBorder, kText, &font_ui_14,
                                    86, 36, on_ui_btn, this, BtnAct::Back, nullptr, 18);
    lv_obj_set_pos(back, 186, 266);

    lv_obj_add_flag(qr_view_, LV_OBJ_FLAG_HIDDEN);
}

void ScreenNetease::build_vol_overlay()
{
    vol_clip_ = make_panel_clip(0);
    vol_overlay_ = lv_obj_create(vol_clip_);
    lv_obj_remove_style_all(vol_overlay_);
    lv_obj_set_size(vol_overlay_, 360, 360);
    lv_obj_set_style_bg_color(vol_overlay_, lv_color_black(), 0);
    lv_obj_set_style_bg_opa(vol_overlay_, LV_OPA_COVER, 0);
    lv_obj_remove_flag(vol_overlay_, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_add_flag(vol_overlay_, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_set_user_data(vol_overlay_, reinterpret_cast<void *>(static_cast<uintptr_t>(BtnAct::VolClose)));
    lv_obj_add_event_cb(vol_overlay_, on_ui_btn, LV_EVENT_SHORT_CLICKED, this);

    center_heading(vol_overlay_, "音量", 46);
    auto *back = make_clean_btn(vol_overlay_, WI_BACK, 0, kSurfHi, kNeCrimson, &font_icons,
                                34, 34, on_ui_btn, this, BtnAct::VolClose);
    lv_obj_set_pos(back, 78, 39);
    auto *card = lv_obj_create(vol_overlay_);
    watch_ui::style_card(card, kSurface, 24, 0);
    lv_obj_set_size(card, 240, 142);
    lv_obj_align(card, LV_ALIGN_TOP_MID, 0, 108);
    auto *icon = make_clean_btn(card, WI_SOUND, kPlayingRow, kPlayingRow, kNeCrimson, &font_icons_28,
                                48, 48, nullptr, nullptr, BtnAct::Back, nullptr, 24);
    lv_obj_align(icon, LV_ALIGN_TOP_LEFT, 25, 19);
    lv_obj_remove_flag(icon, LV_OBJ_FLAG_CLICKABLE);

    vol_popup_lbl_ = lv_label_create(card);
    lv_obj_set_style_text_font(vol_popup_lbl_, &font_ui_20, 0);
    lv_obj_set_style_text_color(vol_popup_lbl_, col(kText), 0);
    lv_label_set_text(vol_popup_lbl_, "0%");
    lv_obj_align(vol_popup_lbl_, LV_ALIGN_TOP_RIGHT, -26, 31);

    vol_slider_ = lv_slider_create(card);
    lv_obj_set_size(vol_slider_, 192, 14);
    lv_obj_align(vol_slider_, LV_ALIGN_BOTTOM_MID, 0, -31);
    lv_slider_set_range(vol_slider_, 0, 100);
    lv_obj_set_ext_click_area(vol_slider_, 16);
    watch_ui::style_capsule_slider(vol_slider_, kNeRed);
    lv_obj_set_style_bg_color(vol_slider_, col(kTrackBg), LV_PART_MAIN);
    lv_obj_set_style_bg_color(vol_slider_, col(kText), LV_PART_KNOB);
    lv_obj_set_style_bg_opa(vol_slider_, LV_OPA_COVER, LV_PART_KNOB);
    lv_obj_set_style_radius(vol_slider_, LV_RADIUS_CIRCLE, LV_PART_KNOB);
    lv_obj_set_style_pad_all(vol_slider_, 3, LV_PART_KNOB);
    lv_obj_add_event_cb(vol_slider_, [](lv_event_t *e) {
        auto *self = static_cast<ScreenNetease *>(lv_event_get_user_data(e));
        auto *sl = static_cast<lv_obj_t *>(lv_event_get_target(e));
        if (!self || !sl) return;
        const auto code = lv_event_get_code(e);
        if (code == LV_EVENT_VALUE_CHANGED || code == LV_EVENT_RELEASED) {
            self->set_volume_direct(lv_slider_get_value(sl), code == LV_EVENT_RELEASED);
        }
    }, LV_EVENT_ALL, this);

}

void ScreenNetease::build_more_overlay()
{
    more_clip_ = make_panel_clip(0);
    more_overlay_ = lv_obj_create(more_clip_);
    lv_obj_remove_style_all(more_overlay_);
    lv_obj_set_size(more_overlay_, 360, 360);
    lv_obj_remove_flag(more_overlay_, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_add_flag(more_overlay_, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_set_user_data(more_overlay_, reinterpret_cast<void *>(static_cast<uintptr_t>(BtnAct::MoreClose)));
    lv_obj_add_event_cb(more_overlay_, on_ui_btn, LV_EVENT_SHORT_CLICKED, this);

    center_heading(more_overlay_, "更多", 46);
    auto *back = make_clean_btn(more_overlay_, WI_BACK, 0, kSurfHi, kNeCrimson, &font_icons,
                                34, 34, on_ui_btn, this, BtnAct::MoreClose);
    lv_obj_set_pos(back, 78, 39);
    auto action = [this](const char *icon, const char *caption, int x, int y, BtnAct act, lv_obj_t **label = nullptr) {
        auto *group = make_clean_btn(more_overlay_, nullptr, kNeRed, kNeRedPress, kText, &font_ui_14,
                                     104, 64, on_ui_btn, this, act, nullptr, 15);
        lv_obj_set_pos(group, x, y);
        if (icon) {
            auto *glyph = lv_label_create(group);
            lv_obj_set_style_text_font(glyph, &font_icons, 0);
            lv_obj_set_style_text_color(glyph, col(kText), 0);
            lv_label_set_text(glyph, icon);
            lv_obj_align(glyph, LV_ALIGN_TOP_MID, 0, 9);
        } else {
            auto draw = [&](const lv_point_precise_t *points, uint32_t count) {
                auto *line = lv_line_create(group);
                lv_line_set_points(line, points, count);
                lv_obj_set_pos(line, 40, 9);
                lv_obj_set_style_line_color(line, col(kText), 0);
                lv_obj_set_style_line_width(line, 2, 0);
                lv_obj_set_style_line_rounded(line, true, 0);
                lv_obj_remove_flag(line, LV_OBJ_FLAG_CLICKABLE);
                lv_obj_remove_flag(line, LV_OBJ_FLAG_SCROLLABLE);
            };
            static constexpr lv_point_precise_t upper[] = {{1, 4}, {22, 4}};
            static constexpr lv_point_precise_t middle[] = {{1, 12}, {22, 12}};
            static constexpr lv_point_precise_t bottom[] = {{1, 20}, {15, 20}};
            static constexpr lv_point_precise_t shaft[] = {{12, 0}, {12, 15}};
            static constexpr lv_point_precise_t arrow[] = {{7, 10}, {12, 15}, {17, 10}};
            static constexpr lv_point_precise_t tray[] = {{2, 16}, {2, 23}, {22, 23}, {22, 16}};
            static constexpr lv_point_precise_t triangle[] = {{18, 14}, {24, 18}, {18, 22}, {18, 14}};
            if (act == BtnAct::MoreDl) {
                draw(shaft, std::size(shaft));
                draw(arrow, std::size(arrow));
                draw(tray, std::size(tray));
            } else {
                draw(upper, std::size(upper));
                draw(middle, std::size(middle));
                draw(bottom, std::size(bottom));
                if (act == BtnAct::OpenQueue) draw(triangle, std::size(triangle));
            }
        }
        auto *text = lv_label_create(group);
        lv_obj_set_style_text_font(text, &font_ui_14, 0);
        lv_obj_set_style_text_color(text, col(kText), 0);
        lv_obj_set_style_text_align(text, LV_TEXT_ALIGN_CENTER, 0);
        lv_obj_set_width(text, 98);
        lv_label_set_text(text, caption);
        lv_obj_align(text, LV_ALIGN_TOP_MID, 0, 39);
        if (label) *label = text;
        return group;
    };
    action(WI_REFRESH, "列表循环", 68, 105, BtnAct::MoreMode, &more_mode_lbl_);
    action(nullptr, "下载", 188, 105, BtnAct::MoreDl, &more_dl_lbl_);
    action(nullptr, "歌词", 68, 183, BtnAct::OpenLyrics);
    action(nullptr, "播放队列", 188, 183, BtnAct::OpenQueue);

}

void ScreenNetease::apply_theme_styles()
{
    applied_theme_ = static_cast<uint32_t>(watch_ui::current_theme_id());
    py_kb_.restyle();
}

void ScreenNetease::build_toast_overlay()
{
    toast_box_ = lv_obj_create(root_);
    watch_ui::style_card(toast_box_, 0x3A1922, 18, 0x7A2738);
    lv_obj_set_width(toast_box_, 224);
    lv_obj_set_height(toast_box_, LV_SIZE_CONTENT);
    lv_obj_set_style_min_height(toast_box_, 36, 0);
    lv_obj_set_style_pad_hor(toast_box_, 14, 0);
    lv_obj_set_style_pad_ver(toast_box_, 8, 0);
    lv_obj_align(toast_box_, LV_ALIGN_TOP_MID, 0, 256);
    lv_obj_remove_flag(toast_box_, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_remove_flag(toast_box_, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_add_flag(toast_box_, LV_OBJ_FLAG_HIDDEN);

    toast_lbl_ = lv_label_create(toast_box_);
    lv_obj_set_width(toast_lbl_, 196);
    lv_label_set_long_mode(toast_lbl_, LV_LABEL_LONG_WRAP);
    lv_obj_set_style_text_font(toast_lbl_, &font_ui_14, 0);
    lv_obj_set_style_text_color(toast_lbl_, col(kText), 0);
    lv_obj_set_style_text_align(toast_lbl_, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_center(toast_lbl_);
}

void ScreenNetease::show_toast(const char *msg, uint32_t duration_ms)
{
    if (!toast_box_ || !toast_lbl_ || !msg || !msg[0] || !is_active_.load(std::memory_order_acquire)) return;
    const std::string clean = watch_ui::sanitize_text(msg, &font_ui_14);
    lv_label_set_text(toast_lbl_, clean.empty() ? msg : clean.c_str());
    lv_obj_remove_flag(toast_box_, LV_OBJ_FLAG_HIDDEN);
    lv_obj_move_foreground(toast_box_);
    if (!toast_timer_) {
        toast_timer_ = lv_timer_create([](lv_timer_t *tm) {
            auto *self = static_cast<ScreenNetease *>(lv_timer_get_user_data(tm));
            lv_timer_pause(tm);
            if (self) self->hide_toast();
        }, duration_ms, this);
    } else {
        lv_timer_set_period(toast_timer_, duration_ms);
        lv_timer_reset(toast_timer_);
        lv_timer_resume(toast_timer_);
    }
}

void ScreenNetease::hide_toast()
{
    if (toast_timer_) lv_timer_pause(toast_timer_);
    if (toast_box_) lv_obj_add_flag(toast_box_, LV_OBJ_FLAG_HIDDEN);
}

void ScreenNetease::destroy_ui()
{
    finish_panel_motion(false);
    has_rendered_tab_ = false;
    rebuild_after_scroll_ = false;
    if (rebuild_queued_) {
        lv_async_call_cancel(on_render_tab, this);
        rebuild_queued_ = false;
    }
    applied_theme_ = 0xFFFFFFFFu;
    py_kb_.destroy();
    playback_ring_ = nullptr;
    voice_ring_ = voice_btn_ = voice_status_lbl_ = nullptr;
    for (auto &b : voice_bars_) b = nullptr;
    lyric_target_y_ = -1;
    free_hw_canvas();
    heart_drawn_valid_ = false;
    bind_prompt_overlay_ = logout_modal_ = unlike_modal_ = song_actions_ = nullptr;
    qr_code_ = nullptr;
    if (root_) {
        lv_obj_delete(root_);
        root_ = nullptr;
    }
    for (auto &dsc : heart_dsc_) lv_image_cache_drop(&dsc);
    heap_caps_free(heart_buf_);
    heart_buf_ = nullptr;
    player_view_ = lyrics_view_ = menu_view_ = search_res_view_ = hw_view_ = py_view_ = qr_view_ = nullptr;
    p_title_lbl_ = p_artist_lbl_ = p_badge_lbl_ = nullptr;
    play_btn_lbl_ = prev_btn_ = next_btn_ = nullptr;
    progress_bar_ = like_btn_ = like_img_ = vol_btn_ = more_btn_ = nullptr;
    list_container_ = now_pill_ = now_pill_lbl_ = now_pill_dot_ = nullptr;
    lyrics_hdr_lbl_ = lyrics_scroll_ = lyrics_empty_lbl_ = nullptr;
    lyric_play_lbl_ = lyric_time_lbl_ = lyric_spacer_ = nullptr;
    for (auto &row : lyric_rows_) row = nullptr;
    for (auto &label : lyric_labels_) label = nullptr;
    for (int i = 0; i < 5; ++i) py_cand_btns_[i] = py_cand_lbls_[i] = nullptr;
    search_res_hdr_lbl_ = search_res_list_ = nullptr;
    hw_query_lbl_ = hw_hint_lbl_ = hw_pad_img_ = nullptr;
    py_query_lbl_ = py_hint_lbl_ = nullptr;
    qr_card_ = qr_status_lbl_ = qr_refresh_btn_ = nullptr;
    vol_overlay_ = vol_popup_lbl_ = vol_slider_ = more_overlay_ = more_dl_lbl_ = more_mode_lbl_ = nullptr;
    more_clip_ = vol_clip_ = player_clip_ = lyrics_clip_ = motion_disc_ = nullptr;
    download_title_ = download_detail_ = download_progress_ = nullptr;
    toast_box_ = toast_lbl_ = nullptr;
}

bool ScreenNetease::is_subview_open() const
{
    if (motion_clip_ || vol_popup_open_ || more_open_ || bind_prompt_overlay_ != nullptr ||
        logout_modal_ != nullptr || unlike_modal_ != nullptr || song_actions_ != nullptr) {
        return true;
    }
    return view_ != View::Player;
}

bool ScreenNetease::can_swipe_left() const
{
    return view_ == View::Player && !motion_clip_ && !vol_popup_open_ && !more_open_ &&
           !bind_prompt_overlay_ && !logout_modal_ && !unlike_modal_;
}

lv_obj_t *ScreenNetease::panel_for(View view) const
{
    switch (view) {
    case View::Player: return player_clip_;
    case View::Menu: return menu_view_;
    case View::Lyrics: return lyrics_clip_;
    case View::SearchResults: return search_res_view_;
    case View::HandwritingSearch: return hw_view_;
    case View::PinyinSearch: return py_view_;
    case View::QrLogin: return qr_view_;
    }
    return nullptr;
}

void ScreenNetease::handle_swipe_left()
{
    if (!can_swipe_left()) return;
    player_from_pill_ = false;
    tab_ = Tab::Browse;
    set_view(View::Menu, 16);
}

void ScreenNetease::handle_back()
{
    if (motion_clip_) return;
    netease_trace::mark(netease_trace::Step::Back, static_cast<int>(view_), static_cast<int>(tab_));
    if (song_actions_) {
        close_song_actions();
        return;
    }
    if (unlike_modal_) {
        close_unlike_modal();
        return;
    }
    if (view_ == View::Lyrics) {
        if (lyrics_has_origin_) {
            animate_panel(lyrics_clip_, lyrics_origin_, 0, false);
        } else {
            set_view(View::Player);
        }
        return;
    }
    if (vol_popup_open_) {
        set_vol_popup(false);
        return;
    }
    if (more_open_) {
        set_more_popup(false, true);
        return;
    }
    if (logout_modal_) {
        close_logout_modal();
        return;
    }
    if (bind_prompt_overlay_) {
        close_bind_prompt_overlay();
        return;
    }
    if (view_ == View::QrLogin) {
        stop_qr_timer();
        destroy_qr_widget();
        set_view(View::Menu, -16);
        if (watch_cloud::CloudClient::get_instance().snapshot().bound) {
            fetch_status_and_liked(false);
        }
        return;
    }
    if (view_ == View::SearchResults) {
        set_view(search_return_view_, -16);
        return;
    }
    if (view_ == View::PinyinSearch) {
        clear_pinyin_buffer();
        set_view(py_return_view_, -16);
        return;
    }
    if (view_ == View::HandwritingSearch) {
        free_hw_canvas();
        set_view(View::Menu, -16);
        return;
    }
    if (view_ == View::Menu) {
        menu_returning_ = tab_ != Tab::Browse && tab_ != Tab::Queue;
        if (tab_ == Tab::Playlist && pl_src_ == PlaylistSource::PlaylistTracks) {
            if (playlist_from_charts_) set_tab(Tab::Charts);
            else {
                pl_src_ = PlaylistSource::UserPlaylists;
                rebuild_active_tab();
            }
        } else if (tab_ == Tab::Browse || tab_ == Tab::Queue) {
            set_view(View::Player, -16);
        } else if (tab_ == Tab::Profile || tab_ == Tab::CacheQuality) {
            set_tab(Tab::Account);
        } else if (tab_ == Tab::Downloads && opened_upgrade_progress_) {
            opened_upgrade_progress_ = false;
            set_tab(Tab::CacheQuality);
            scan_quality_upgrades();
        } else {
            set_tab(Tab::Browse);
        }
    }
}

bool ScreenNetease::owns_drag_at(const lv_point_t &point) const
{
    if (motion_clip_ || progress_dragging_ || voice_holding_ ||
        unlike_modal_ || logout_modal_ || bind_prompt_overlay_ || song_actions_) {
        return true;
    }
    if (vol_popup_open_ && vol_slider_) {
        lv_area_t area{};
        lv_obj_get_coords(vol_slider_, &area);
        return point.x >= area.x1 - 16 && point.x <= area.x2 + 16 &&
               point.y >= area.y1 - 16 && point.y <= area.y2 + 16;
    }
    if (view_ == View::HandwritingSearch && hw_pad_img_) {
        lv_area_t area{};
        lv_obj_get_coords(hw_pad_img_, &area);
        if (point.x >= area.x1 - 8 && point.x <= area.x2 + 8 &&
            point.y >= area.y1 - 8 && point.y <= area.y2 + 8) {
            return true;
        }
    }
    if (view_ == View::Player && can_seek_current_track() && progress_bar_) {
        lv_area_t area{};
        lv_obj_get_coords(progress_bar_, &area);
        return point.x >= area.x1 - 8 && point.x <= area.x2 + 8 &&
               point.y >= area.y1 - 8 && point.y <= area.y2 + 8;
    }
    return false;
}

bool ScreenNetease::on_enter(const std::string &from_state, const std::string &action)
{
    ESP_LOGI(TAG, "Entering Netease from '%s' action '%s'", from_state.c_str(), action.c_str());
    is_active_.store(true, std::memory_order_release);
    if (applied_theme_ != static_cast<uint32_t>(watch_ui::current_theme_id())) {
        apply_theme_styles();
    }
    volume_ = GeneralServices::get_instance().user_volume(volume_);
    last_online_state_ = is_network_available();
    reconcile_cached_session_with_cloud();
    set_view(View::Player);
    lv_screen_load(root_);
    if (!local_caches_loaded_) media_sd_generation_ = storage::sd_generation();
    load_local_caches();
    if (storage::sd_ready() && loaded_cache_generation_ != media::netease_cache::cache_generation()) {
        refresh_cached_song_ids();
    }

    if (!refresh_timer_) {
        refresh_timer_ = lv_timer_create([](lv_timer_t *tm) {
            auto *self = static_cast<ScreenNetease *>(lv_timer_get_user_data(tm));
            if (self) self->refresh_playback_status();
        }, 500, this);
    } else {
        lv_timer_set_period(refresh_timer_, 500);
        lv_timer_reset(refresh_timer_);
        lv_timer_resume(refresh_timer_);
    }

    if (!Display::get_instance().set_active_source_role(Display::DrawSource::Lvgl, [this]() {
            if (!is_active_.load(std::memory_order_acquire) || !root_) return;
            lv_obj_invalidate(root_);
            if (auto *refresh = lv_display_get_refr_timer(lv_obj_get_display(root_))) lv_timer_ready(refresh);
        })) {
        return false;
    }
    return true;
}

bool ScreenNetease::on_exit(const std::string &to_state, const std::string &action)
{
    ESP_LOGI(TAG, "Exiting Netease to '%s' action '%s'", to_state.c_str(), action.c_str());
    if (interruption_seen_) interruption_epoch_ = 0;
    is_active_.store(false, std::memory_order_release);
    pending_voice_resume_ = false;
    queue_anchoring_ = false;
    queue_window_loading_ = false;
    finish_panel_motion(false);
    player_from_pill_ = false;
    reset_voice_ui(voice_holding_ || voice_mode_ != 0);
    rebuild_after_scroll_ = false;
    if (rebuild_queued_) {
        lv_async_call_cancel(on_render_tab, this);
        rebuild_queued_ = false;
    }
    lv_obj_stop_scroll_anim(list_container_);
    progress_dragging_ = false;
    set_vol_popup(false, false);
    set_more_popup(false);
    close_song_actions();
    close_unlike_modal();
    close_bind_prompt_overlay();
    close_logout_modal();
    hide_toast();
    stop_qr_timer();
    destroy_qr_widget();
    free_hw_canvas();
    clear_pinyin_buffer();

    // The same poll detects EOF for external SD tracks even when they have no lyrics.
    const bool keep_bg_sync = play_state_ == 1 || expect_auto_next_;
    if (refresh_timer_) {
        if (keep_bg_sync) {
            lv_timer_set_period(refresh_timer_, 700);
        } else {
            lv_timer_pause(refresh_timer_);
        }
    }
    if (!keep_bg_sync && lyric_tick_timer_) {
        lv_timer_pause(lyric_tick_timer_);
    }
    lv_screen_load(init_screen_);
    return true;
}

void ScreenNetease::set_view(View v, int slide_offset)
{
    const View prev = view_;
    if (prev != v) finish_panel_motion(false);
    if (prev != v) netease_trace::mark(netease_trace::Step::View, static_cast<int>(prev), static_cast<int>(v));
    view_ = v;
    auto toggle = [&](lv_obj_t *obj, bool show) {
        if (obj && lv_obj_has_flag(obj, LV_OBJ_FLAG_HIDDEN) != !show) {
            lv_obj_set_flag(obj, LV_OBJ_FLAG_HIDDEN, !show);
        }
    };
    toggle(player_clip_, v == View::Player || v == View::Lyrics);
    toggle(lyrics_clip_, v == View::Lyrics);
    toggle(menu_view_, v == View::Menu);
    toggle(search_res_view_, v == View::SearchResults);
    toggle(hw_view_, v == View::HandwritingSearch);
    toggle(py_view_, v == View::PinyinSearch);
    toggle(qr_view_, v == View::QrLogin);
    if (v == View::Lyrics) lv_obj_move_foreground(lyrics_clip_);
    else if (v != View::Player) {
        player_from_pill_ = false;
        if (more_open_) set_more_popup(false);
    }
    if (prev == View::Lyrics && v != View::Lyrics) lyrics_has_origin_ = false;

    if (prev == View::HandwritingSearch && v != View::HandwritingSearch) {
        free_hw_canvas();
    }
    if (prev == View::Menu && v != View::Menu) {
        reset_voice_ui(voice_holding_ || voice_mode_ != 0);
        rebuild_after_scroll_ = false;
        lv_obj_stop_scroll_anim(list_container_);
    }

    if (v == View::Player) {
        update_player_ui();
    } else if (v == View::Lyrics) {
        lyrics_manual_scroll_until_us_ = 0;
        if (active_is_online_ && current_online_.id > 0 &&
                (current_online_.id != lyric_song_id_ || lyric_request_failed_)) {
            fetch_song_lyric(current_online_.id);
        } else if (!active_is_online_ && current_local_.url.starts_with("file://sdcard/music/netease/") &&
                   (lyric_local_url_ != current_local_.url || lyric_request_failed_)) {
            fetch_song_lyric(0);
        } else {
            update_lyrics_ui(true);
        }
    } else if (v == View::Menu) {
        update_now_playing_pill();
        rebuild_active_tab();
    } else if (v == View::SearchResults) {
        rebuild_search_results();
    } else if (v == View::HandwritingSearch) {
        ensure_hw_canvas();
        update_input_bars();
    } else if (v == View::PinyinSearch) {
        update_input_bars();
    }
    if (prev != v) lv_obj_invalidate(root_);
    if (prev != v && slide_offset != 0) {
        auto &display = Display::get_instance();
        display.pending_touch_frame_us_ = esp_timer_get_time();
        display.lock_input_for_ms(120);
        if (lv_obj_t *target = panel_for(v)) {
            lv_obj_update_layout(target);
            watch_ui::slide_in_panel_x(target, slide_offset, 110);
        }
    }
}

void ScreenNetease::set_tab(Tab tab)
{
    if (tab_ != Tab::Search || tab != Tab::Search) {
        reset_voice_ui(true);
    }
    tab_ = tab;
    if (tab == Tab::Playlist && logged_in_ && is_network_available()) {
        if (pl_src_ == PlaylistSource::Daily && daily_songs_.empty()) fetch_daily_recommend(false);
        else if (pl_src_ == PlaylistSource::UserPlaylists && user_playlists_.empty()) fetch_user_playlists(false);
        else if (pl_src_ == PlaylistSource::Liked && liked_songs_.empty()) load_liked_page(0, false);
    } else if (tab == Tab::Offline) {
        scan_offline_songs();
    } else if (tab == Tab::Charts && charts_.empty() && is_network_available()) {
        fetch_charts();
    } else if (tab == Tab::Account) {
        Display::get_instance().send_storage_task([this]() { refresh_cache_stats(); });
    }
    rebuild_active_tab();
}

lv_obj_t *ScreenNetease::make_panel_clip(uint32_t color)
{
    auto *clip = lv_obj_create(root_);
    lv_obj_remove_style_all(clip);
    lv_obj_set_size(clip, 360, 360);
    lv_obj_set_style_bg_color(clip, col(color), 0);
    lv_obj_set_style_bg_opa(clip, LV_OPA_COVER, 0);
    lv_obj_remove_flag(clip, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_add_flag(clip, LV_OBJ_FLAG_HIDDEN);
    return clip;
}

void ScreenNetease::animate_panel(lv_obj_t *clip, const lv_area_t &origin, uint32_t color, bool opening)
{
    finish_panel_motion(false);
    motion_clip_ = clip;
    motion_origin_ = origin;
    motion_color_ = color;
    motion_opening_ = opening;
    lv_anim_delete(clip, nullptr);
    lv_obj_set_x(clip, 0);
    lv_obj_add_flag(clip, LV_OBJ_FLAG_HIDDEN);
    lv_obj_set_style_radius(motion_disc_, LV_RADIUS_CIRCLE, 0);
    lv_obj_move_foreground(motion_disc_);
    lv_obj_remove_flag(motion_disc_, LV_OBJ_FLAG_HIDDEN);
    const uint32_t duration = opening ? 170 : 145;
    auto &display = Display::get_instance();
    display.pending_touch_frame_us_ = esp_timer_get_time();
    display.lock_input_for_ms(duration + 10);
    if (!watch_ui::animate_progress(motion_disc_, this, opening ? 0 : 256, opening ? 256 : 0, duration,
            [](lv_anim_t *anim, int32_t progress) {
                auto &self = *static_cast<ScreenNetease *>(lv_anim_get_user_data(anim));
                if (self.motion_clip_ == self.lyrics_clip_) {
                    watch_ui::position_disc_reveal(self.motion_disc_, self.motion_origin_, progress);
                } else {
                    watch_ui::position_card_reveal(self.motion_disc_, self.motion_origin_, 20, progress);
                }
                lv_obj_set_style_bg_color(self.motion_disc_,
                    lv_color_mix(col(self.motion_color_), col(kPlayingRow), progress * 255 / 256), 0);
            }, [](lv_anim_t *anim) {
                static_cast<ScreenNetease *>(lv_anim_get_user_data(anim))->finish_panel_motion(true);
            })) finish_panel_motion(true);
}

void ScreenNetease::finish_panel_motion(bool commit)
{
    if (!motion_clip_) return;
    auto *clip = motion_clip_;
    motion_clip_ = nullptr;
    lv_anim_delete(motion_disc_, nullptr);
    lv_obj_add_flag(motion_disc_, LV_OBJ_FLAG_HIDDEN);
    if (clip == player_clip_) {
        if (commit && !motion_opening_) set_view(View::Menu);
        else if (view_ == View::Player) {
            lv_obj_add_flag(menu_view_, LV_OBJ_FLAG_HIDDEN);
            lv_obj_remove_flag(clip, LV_OBJ_FLAG_HIDDEN);
            lv_obj_update_layout(clip);
            lv_obj_move_foreground(clip);
        }
    } else if (clip == lyrics_clip_) {
        if (commit && !motion_opening_) set_view(View::Player);
        else if (view_ == View::Lyrics) {
            lv_obj_remove_flag(clip, LV_OBJ_FLAG_HIDDEN);
            lv_obj_update_layout(clip);
            lv_obj_move_foreground(clip);
        }
    } else {
        const bool visible = clip == more_clip_ ? more_open_ : vol_popup_open_;
        if (lv_obj_has_flag(clip, LV_OBJ_FLAG_HIDDEN) != !visible) {
            lv_obj_set_flag(clip, LV_OBJ_FLAG_HIDDEN, !visible);
        }
        if (visible) {
            lv_obj_update_layout(clip);
            lv_obj_move_foreground(clip);
        }
    }
}

void ScreenNetease::set_vol_popup(bool open, bool animate)
{
    const bool changed = vol_popup_open_ != open;
    vol_popup_open_ = open;
    if (!vol_clip_) return;
    if (open && changed) lv_obj_get_coords(vol_btn_, &volume_origin_);
    if (open && vol_slider_) {
        volume_ = GeneralServices::get_instance().user_volume(volume_);
        lv_slider_set_value(vol_slider_, volume_, LV_ANIM_OFF);
        set_volume_direct(volume_, false);
    }
    if (changed && animate && view_ == View::Player && is_active_.load() && lv_screen_active() == root_) {
        animate_panel(vol_clip_, volume_origin_, 0, open);
    } else {
        lv_obj_set_flag(vol_clip_, LV_OBJ_FLAG_HIDDEN, !open);
    }
}

void ScreenNetease::set_more_popup(bool open, bool animate)
{
    const bool changed = open != more_open_;
    if (changed) netease_trace::mark(netease_trace::Step::More, open);
    more_open_ = open;
    if (!more_clip_) return;
    if (open && changed) lv_obj_get_coords(more_btn_, &more_origin_);
    if (changed && animate && view_ == View::Player && is_active_.load() && lv_screen_active() == root_) {
        animate_panel(more_clip_, more_origin_, 0, open);
    } else if (motion_clip_ != more_clip_) {
        lv_obj_set_flag(more_clip_, LV_OBJ_FLAG_HIDDEN, !open);
    }
    if (!open) return;

    auto set_caption = [](lv_obj_t *label, const char *text) {
        if (std::strcmp(lv_label_get_text(label), text) != 0) lv_label_set_text(label, text);
    };
    if (more_dl_lbl_) {
        if (!active_is_online_) {
            set_caption(more_dl_lbl_, "已保存");
        } else if (is_song_downloaded(current_online_.title, current_online_.artist)) {
            set_caption(more_dl_lbl_, "已下载");
        } else if (pending_download_song_id_ == current_online_.id && !pending_download_title_.empty()) {
            set_caption(more_dl_lbl_, "准备中...");
        } else {
            const auto auto_dl = media::netease_cache::auto_download_status();
            const auto dl = media::MusicDownloader::get_instance().status();
            if (auto_dl.active && auto_dl.song_id == current_online_.id) {
                char buf[28];
                snprintf(buf, sizeof(buf), "下载中 %d%%", std::clamp(auto_dl.percent, 0, 99));
                set_caption(more_dl_lbl_, buf);
            } else if (dl.state == media::DownloadState::Downloading && dl.song_name == current_online_.title) {
                char buf[28];
                if (dl.percent >= 0) snprintf(buf, sizeof(buf), "下载中 %d%%", std::clamp(dl.percent, 0, 99));
                else snprintf(buf, sizeof(buf), "下载中...");
                set_caption(more_dl_lbl_, buf);
            } else if (dl.state == media::DownloadState::Paused && dl.song_name == current_online_.title) {
                char buf[28];
                if (dl.percent >= 0) snprintf(buf, sizeof(buf), "已暂停 %d%%", std::clamp(dl.percent, 0, 99));
                else snprintf(buf, sizeof(buf), "已暂停");
                set_caption(more_dl_lbl_, buf);
            } else {
                set_caption(more_dl_lbl_, "下载");
            }
        }
    }
    if (more_mode_lbl_) {
        const char *mtxt = (play_mode_ == PlayMode::SingleLoop) ? "单曲循环"
                         : (play_mode_ == PlayMode::Shuffle ? "随机播放" : "列表循环");
        set_caption(more_mode_lbl_, mtxt);
    }
}

void ScreenNetease::update_now_playing_pill()
{
    if (!now_pill_ || !now_pill_lbl_) return;
    const std::string &title = active_is_online_ ? current_online_.title : current_local_.title;
    const bool song_list = tab_ == Tab::Queue ||
        (tab_ == Tab::Playlist && (pl_src_ == PlaylistSource::Liked || pl_src_ == PlaylistSource::Daily));
    const bool has_track = !song_list && !title.empty();
    if (lv_obj_has_flag(now_pill_, LV_OBJ_FLAG_HIDDEN) == has_track) {
        lv_obj_set_flag(now_pill_, LV_OBJ_FLAG_HIDDEN, !has_track);
    }
    if (!has_track) return;
    const std::string clean = watch_ui::sanitize_text(title, &font_ui_14);
    const std::string txt = clean.empty() ? "正在播放" : clean;
    if (std::strcmp(lv_label_get_text(now_pill_lbl_), txt.c_str()) != 0) {
        lv_label_set_text(now_pill_lbl_, txt.c_str());
    }
    const auto dot_color = col(play_state_ == 1 ? kNeRed : kSub);
    if (now_pill_dot_ && !lv_color_eq(lv_obj_get_style_bg_color(now_pill_dot_, LV_PART_MAIN), dot_color)) {
        lv_obj_set_style_bg_color(now_pill_dot_, dot_color, 0);
    }
}

void ScreenNetease::update_downloads(const media::DownloadStatus &status)
{
    if (view_ != View::Menu || tab_ != Tab::Downloads || !download_title_) return;
    using media::DownloadState;
    const auto auto_dl = media::netease_cache::auto_download_status();
    const bool pending = !pending_download_title_.empty();
    const bool active = (status.final_path.starts_with("/sdcard/music/netease/") ||
                         status.final_path.starts_with("/sdcard/music/.netease_cache/")) &&
                        (status.state == DownloadState::Downloading || status.state == DownloadState::Paused);
    const bool show_progress = pending || auto_dl.active || active;
    const std::string raw_title = pending ? pending_download_title_
                                : (auto_dl.active ? auto_dl.title : status.song_name);
    const auto title = show_progress ? watch_ui::sanitize_text(raw_title, &font_ui_20) : std::string("暂无下载任务");
    if (title != lv_label_get_text(download_title_)) {
        lv_label_set_text(download_title_, title.c_str());
        lv_obj_align(download_title_, LV_ALIGN_TOP_MID, 0, show_progress ? 15 : 38);
    }
    lv_obj_set_flag(download_detail_, LV_OBJ_FLAG_HIDDEN, !show_progress);
    lv_obj_set_flag(download_progress_, LV_OBJ_FLAG_HIDDEN, !show_progress);
    if (!show_progress) return;

    const int progress = pending ? 0
                       : (auto_dl.active ? std::clamp(auto_dl.percent, 0, 99) : std::clamp(status.percent, 0, 100));
    char detail[40];
    if (pending) {
        snprintf(detail, sizeof(detail), "正在准备...");
    } else if (auto_dl.active) {
        snprintf(detail, sizeof(detail), "边听边下 %d%%", progress);
    } else if (status.total_bytes <= 0) {
        snprintf(detail, sizeof(detail), "%s", status.message.c_str());
    } else {
        snprintf(detail, sizeof(detail), "%s %d%%", status.state == DownloadState::Paused ? "已暂停" : "下载中", progress);
    }
    if (std::strcmp(lv_label_get_text(download_detail_), detail) != 0) lv_label_set_text(download_detail_, detail);
    if (lv_bar_get_value(download_progress_) != progress) lv_bar_set_value(download_progress_, progress, LV_ANIM_OFF);
}

bool ScreenNetease::rendered_tab_matches() const
{
    if (tab_ == Tab::Queue) {
        const bool online_q = active_is_online_ && (!playing_queued_song_ || pre_queue_online_);
        const int base = (online_q && !using_liked_queue_ && !using_playlist_queue_ &&
                          voice_liked_total_ > 0 && play_mode_ != PlayMode::Shuffle)
                         ? voice_liked_offset_ : (online_q && using_playlist_queue_ ? active_playlist_base_ : 0);
        return has_rendered_tab_ && tab_ == rendered_tab_ &&
               queue_view_start_ == rendered_queue_start_ && base == rendered_queue_base_;
    }
    const int start = pl_src_ == PlaylistSource::Daily ? daily_view_start_ : liked_view_start_;
    return has_rendered_tab_ && tab_ == rendered_tab_ &&
           (tab_ == Tab::Browse || (pl_src_ == rendered_source_ &&
            selected_pl_id_ == rendered_playlist_ && start == rendered_liked_start_));
}

void ScreenNetease::rebuild_active_tab()
{
    if (!list_container_ || view_ != View::Menu || !is_active_.load(std::memory_order_acquire)) return;
    if (!rebuild_queued_) {
        rebuild_queued_ = lv_async_call(on_render_tab, this) == LV_RESULT_OK;
    }
}

void ScreenNetease::on_render_tab(void *arg)
{
    auto *self = static_cast<ScreenNetease *>(arg);
    self->rebuild_queued_ = false;
    if (!self->is_active_.load() || self->view_ != View::Menu || !self->list_container_) return;
    const bool same = self->rendered_tab_matches();
    if (same && self->tab_ == Tab::Browse) {
        self->menu_returning_ = false;
        self->rebuild_after_scroll_ = false;
        lv_obj_remove_flag(self->list_container_, LV_OBJ_FLAG_HIDDEN);
        self->update_now_playing_pill();
        return;
    }
    if (same && (Display::get_instance().pointer_pressed_ || lv_obj_is_scrolling(self->list_container_))) {
        self->rebuild_after_scroll_ = true;
        return;
    }
    self->rebuild_after_scroll_ = false;
    const auto in_settings = [](Tab tab) {
        return tab == Tab::Account || tab == Tab::Profile || tab == Tab::CacheQuality;
    };
    const bool change_page = self->has_rendered_tab_ &&
        (self->tab_ != self->rendered_tab_ || self->pl_src_ != self->rendered_source_ ||
         self->selected_pl_id_ != self->rendered_playlist_) &&
        !in_settings(self->tab_) && !in_settings(self->rendered_tab_);
    const bool returning = std::exchange(self->menu_returning_, false);
    if (!same && self->has_rendered_tab_ && self->rendered_tab_ == Tab::Browse) {
        self->browse_scroll_y_ = std::max<int32_t>(0, lv_obj_get_scroll_y(self->list_container_));
    }
    if (!same) {
        auto &display = Display::get_instance();
        if (display.pointer_pressed_ || lv_obj_is_scrolling(self->list_container_)) display.cancel_pointer_press();
        lv_obj_stop_scroll_anim(self->list_container_);
    }
    const int y = same ? lv_obj_get_scroll_y(self->list_container_)
                      : self->tab_ == Tab::Browse ? self->browse_scroll_y_ : 0;
    netease_trace::mark(netease_trace::Step::RebuildBegin, static_cast<int>(self->tab_),
                        static_cast<int>(heap_caps_get_free_size(MALLOC_CAP_INTERNAL) / 1024));
    self->render_active_tab();
    lv_obj_remove_flag(self->list_container_, LV_OBJ_FLAG_HIDDEN);
    lv_obj_update_layout(self->list_container_);
    if (self->tab_ == Tab::Queue && self->queue_focus_current_) {
        int32_t target_y = 0;
        if (self->queue_current_row_) {
            const int32_t row_y = lv_obj_get_y(self->queue_current_row_);
            const int32_t row_h = lv_obj_get_height(self->queue_current_row_);
            const int32_t view_h = lv_obj_get_height(self->list_container_);
            target_y = std::max<int32_t>(0, row_y - std::max<int32_t>(0, (view_h - row_h) / 2));
            self->queue_focus_current_ = false;
        } else {
            const bool queue_pending =
                !self->playback_history_loaded_ || self->status_loading_ || self->liked_loading_ ||
                self->voice_liked_loading_ || self->queue_window_loading_ || self->queue_anchoring_ ||
                self->pl_tracks_loading_ ||
                (!self->active_is_online_ && !self->offline_scanned_) ||
                (self->active_is_online_ && self->current_online_.id > 0 && self->active_idx_ < 0 &&
                 self->using_liked_queue_ && self->logged_in_ && !self->status_received_);
            if (!queue_pending) self->queue_focus_current_ = false;
        }
        lv_obj_scroll_to_y(self->list_container_, target_y, LV_ANIM_OFF);
    } else {
        lv_obj_scroll_to_y(self->list_container_, y, LV_ANIM_OFF);
    }
    self->rendered_tab_ = self->tab_;
    self->rendered_source_ = self->pl_src_;
    self->rendered_playlist_ = self->selected_pl_id_;
    self->rendered_liked_start_ = self->pl_src_ == PlaylistSource::Daily ? self->daily_view_start_ : self->liked_view_start_;
    self->rendered_queue_start_ = self->queue_view_start_;
    {
        const bool online_q = self->active_is_online_ && (!self->playing_queued_song_ || self->pre_queue_online_);
        self->rendered_queue_base_ = (online_q && !self->using_liked_queue_ && !self->using_playlist_queue_ &&
                                      self->voice_liked_total_ > 0 && self->play_mode_ != PlayMode::Shuffle)
                                     ? self->voice_liked_offset_ :
                                     (online_q && self->using_playlist_queue_ ? self->active_playlist_base_ : 0);
    }
    self->has_rendered_tab_ = true;
    netease_trace::mark(netease_trace::Step::RebuildEnd, static_cast<int>(self->tab_));
    if (!same) lv_obj_invalidate(self->menu_view_);
    if (change_page) {
        auto &display = Display::get_instance();
        display.pending_touch_frame_us_ = esp_timer_get_time();
        display.lock_input_for_ms(110);
        watch_ui::slide_in_x(self->list_container_, returning ? -12 : 12, 105);
    }
}

void ScreenNetease::render_active_tab()
{
    voice_ring_ = voice_btn_ = voice_status_lbl_ = nullptr;
    download_title_ = download_detail_ = download_progress_ = nullptr;
    for (auto &b : voice_bars_) b = nullptr;
    lv_obj_clean(list_container_);
    const char *title = "音乐库";
    switch (tab_) {
    case Tab::Browse: break;
    case Tab::Playlist:
        title = pl_src_ == PlaylistSource::Liked ? "我喜欢" : pl_src_ == PlaylistSource::Daily ? "每日推荐" : "歌单";
        break;
    case Tab::Search: title = "搜歌"; break;
    case Tab::Offline: title = "已下载"; break;
    case Tab::Downloads: title = "正在下载"; break;
    case Tab::Account: title = "设置"; break;
    case Tab::Charts: title = "排行榜"; break;
    case Tab::Recent: title = "最近播放"; break;
    case Tab::Profile: title = "账号"; break;
    case Tab::Queue: title = "播放队列"; break;
    case Tab::CacheQuality: title = "缓存音乐品质"; break;
    }
    lv_label_set_text(menu_heading_, title);
    const bool liked_tab = tab_ == Tab::Playlist && pl_src_ == PlaylistSource::Liked;
    const bool queue_tab = tab_ == Tab::Queue;
    const bool song_cards = (tab_ == Tab::Playlist && (liked_tab || pl_src_ == PlaylistSource::Daily)) || queue_tab;
    const bool paged_meta = liked_tab || queue_tab;
    queue_current_row_ = nullptr;
    lv_obj_set_flag(liked_meta_, LV_OBJ_FLAG_HIDDEN, true);
    lv_obj_set_flag(liked_nav_, LV_OBJ_FLAG_HIDDEN, true);
    lv_obj_set_y(list_container_, paged_meta ? 100 : 92);
    // Three whole song cards fit above the fixed page controls, including
    // both gaps. Keep the viewport out of the pager's hit area.
    constexpr int song_row_h = 54;
    constexpr int song_gap = 7;
    constexpr int song_view_h = 3 * song_row_h + 2 * song_gap;
    lv_obj_set_height(list_container_, song_cards ? song_view_h + (paged_meta ? 0 : 4) : 207);
    lv_obj_set_style_pad_top(list_container_, paged_meta ? 0 : 4, 0);
    lv_obj_set_style_pad_bottom(list_container_, song_cards ? 0 : 20, 0);
    lv_obj_set_style_pad_row(list_container_, song_cards ? song_gap : 8, 0);
    update_now_playing_pill();

    auto add_info = [&](const char *msg, uint32_t c = kSub) {
        lv_obj_t *l = lv_label_create(list_container_);
        lv_obj_set_style_text_font(l, &font_ui_14, 0);
        lv_obj_set_style_text_color(l, col(c), 0);
        lv_obj_set_width(l, 224);
        lv_label_set_long_mode(l, LV_LABEL_LONG_WRAP);
        lv_obj_set_style_text_align(l, LV_TEXT_ALIGN_CENTER, 0);
        lv_label_set_text(l, msg);
    };

    const auto cloud = cloud_binding_state();
    const bool bound = media::netease_offline::binding_active(cloud);
    const bool offline = !media::netease_offline::is_network_available(cloud);
    const bool confirmed_unbound = cloud.binding_verified && !bound;
    auto offline_prefix_for = [&](const OnlineSong &s) -> const char * {
        if (!offline || s.id <= 0) return nullptr;
        if (is_song_downloaded(s.title, s.artist)) return "[已下载] ";
        if (is_song_cached(s.id)) return "[已缓存] ";
        return nullptr;
    };

    auto add_browse_row = [&](const char *icon, const char *text, BtnAct act, uint32_t accent = kNeCrimson,
                              uint32_t surface = kSurface) {
        auto *row = make_clean_btn(list_container_, nullptr, surface, kSurfHi, kText, &font_ui_20,
                                   224, 48, on_ui_btn, this, act, nullptr, 14);
        auto *mark = make_clean_btn(row, icon, kBg, kBg, accent, &font_icons, 32, 32, nullptr, nullptr);
        lv_obj_remove_flag(mark, LV_OBJ_FLAG_CLICKABLE);
        lv_obj_align(mark, LV_ALIGN_LEFT_MID, 8, 0);
        auto *label = lv_label_create(row);
        lv_obj_set_style_text_font(label, &font_ui_20, 0);
        lv_obj_set_style_text_color(label, col(kText), 0);
        lv_label_set_text(label, text);
        lv_obj_align(label, LV_ALIGN_LEFT_MID, 52, 0);
        auto *chevron = lv_label_create(row);
        lv_obj_set_style_text_font(chevron, &font_icons, 0);
        lv_obj_set_style_text_color(chevron, col(kDim), 0);
        lv_label_set_text(chevron, WI_CHEV_R);
        lv_obj_align(chevron, LV_ALIGN_RIGHT_MID, -12, 0);
    };
    if ((tab_ == Tab::Offline || tab_ == Tab::Downloads || tab_ == Tab::CacheQuality) && !storage::sd_ready()) {
        add_info(storage::sd_unavailable_message());
        return;
    }
    if (tab_ == Tab::CacheQuality) {
        if (quality_loading_) {
            add_info("正在读取歌曲");
            return;
        }
        if (quality_upgrades_.empty()) {
            add_info("暂无可升级的标准音质歌曲");
            return;
        }
        make_clean_btn(list_container_, "全部升级到高音质", kNeRed, kNeCrimson, kText, &font_ui_20,
                       224, 50, on_ui_btn, this, BtnAct::UpgradeAll, nullptr, 20);
        const size_t end = std::min(quality_upgrades_.size(), (quality_page_ + 1) * 10);
        for (size_t i = quality_page_ * 10; i < end; ++i) {
            const auto &job = quality_upgrades_[i];
            auto *row = make_clean_btn(list_container_, nullptr, kSurface, kSurfHi, kText, &font_ui_20,
                                       224, 58, nullptr, nullptr, BtnAct::Back, nullptr, 15);
            auto *name = lv_label_create(row);
            lv_obj_set_width(name, 170);
            lv_obj_set_style_text_font(name, &font_ui_20, 0);
            lv_obj_set_style_text_color(name, col(kText), 0);
            lv_label_set_long_mode(name, LV_LABEL_LONG_DOT);
            const auto title = watch_ui::sanitize_text(job.title, &font_ui_20);
            lv_label_set_text(name, title.c_str());
            lv_obj_align(name, LV_ALIGN_TOP_LEFT, 15, 6);
            auto *detail = lv_label_create(row);
            lv_obj_set_style_text_font(detail, &font_ui_14, 0);
            lv_obj_set_style_text_color(detail, col(kSub), 0);
            lv_label_set_text(detail, job.destination.starts_with("/sdcard/music/netease/") ?
                                      "标准音质 · 已下载" : "标准音质 · 已缓存");
            lv_obj_align(detail, LV_ALIGN_BOTTOM_LEFT, 15, -7);
            auto *chevron = lv_label_create(row);
            lv_obj_set_style_text_font(chevron, &font_icons, 0);
            lv_obj_set_style_text_color(chevron, col(kNeRed), 0);
            lv_label_set_text(chevron, WI_CHEV_R);
            lv_obj_align(chevron, LV_ALIGN_RIGHT_MID, -12, 0);
            lv_obj_set_user_data(row, reinterpret_cast<void *>(i + 1));
            lv_obj_add_event_cb(row, [](lv_event_t *ev) {
                auto *self = static_cast<ScreenNetease *>(lv_event_get_user_data(ev));
                if (!Display::get_instance().is_click_allowed() || !self->rendered_tab_matches()) return;
                auto *obj = static_cast<lv_obj_t *>(lv_event_get_current_target(ev));
                self->start_quality_upgrade(static_cast<int>(reinterpret_cast<uintptr_t>(lv_obj_get_user_data(obj))) - 1);
            }, LV_EVENT_SHORT_CLICKED, this);
        }
        if (quality_page_ > 0) add_browse_row(WI_CHEV_R, "上一页", BtnAct::QualityPrev);
        if (end < quality_upgrades_.size()) add_browse_row(WI_CHEV_R, "下一页", BtnAct::QualityNext);
        if (!player_note_.empty()) add_info(player_note_.c_str());
        return;
    }
    if (tab_ == Tab::Browse) {
        add_browse_row(WI_MUSIC, "我喜欢", BtnAct::OpenLiked, kNeCrimson, kPlayingRow);
        add_browse_row(WI_REFRESH, "正在下载", BtnAct::TabDownloads, 0xFF9A81);
        add_browse_row(WI_FOLDER, "已下载", BtnAct::TabOffline, 0x66DEC0);
        add_browse_row(WI_PLAY, "最近播放", BtnAct::OpenRecent, 0xCBB2FF);
        add_browse_row(WI_SEARCH, "搜索", BtnAct::TabSearch, 0x90C8FF);
        add_browse_row(WI_MUSIC, "每日推荐", BtnAct::OpenDaily, 0xF9C7FF);
        add_browse_row(WI_MUSIC, "排行榜", BtnAct::OpenCharts, 0xFFCF81);
        add_browse_row(WI_FOLDER, "我的歌单", BtnAct::OpenPlaylists, 0x9FBEFF);
        add_browse_row(WI_SETTINGS, "设置", BtnAct::TabAccount, kSub);
        return;
    }
    if (tab_ == Tab::Downloads) {
        auto *card = lv_obj_create(list_container_);
        watch_ui::style_card(card, 0x21181B, 17);
        lv_obj_set_size(card, 224, 88);
        download_title_ = lv_label_create(card);
        lv_obj_set_width(download_title_, 202);
        lv_obj_set_style_text_font(download_title_, &font_ui_20, 0);
        lv_obj_set_style_text_color(download_title_, col(kText), 0);
        lv_obj_set_style_text_align(download_title_, LV_TEXT_ALIGN_CENTER, 0);
        lv_label_set_long_mode(download_title_, LV_LABEL_LONG_DOT);
        lv_obj_align(download_title_, LV_ALIGN_TOP_MID, 0, 15);
        download_detail_ = lv_label_create(card);
        lv_obj_set_style_text_font(download_detail_, &font_ui_14, 0);
        lv_obj_set_style_text_color(download_detail_, col(kSub), 0);
        lv_obj_align(download_detail_, LV_ALIGN_TOP_MID, 0, 40);
        download_progress_ = lv_bar_create(card);
        lv_obj_remove_style_all(download_progress_);
        lv_obj_set_size(download_progress_, 188, 5);
        lv_obj_set_style_bg_color(download_progress_, col(kBorder), LV_PART_MAIN);
        lv_obj_set_style_bg_opa(download_progress_, LV_OPA_COVER, LV_PART_MAIN);
        lv_obj_set_style_radius(download_progress_, 3, LV_PART_MAIN);
        lv_obj_set_style_bg_color(download_progress_, col(kNeRed), LV_PART_INDICATOR);
        lv_obj_set_style_bg_opa(download_progress_, LV_OPA_COVER, LV_PART_INDICATOR);
        lv_obj_set_style_radius(download_progress_, 3, LV_PART_INDICATOR);
        lv_obj_align(download_progress_, LV_ALIGN_BOTTOM_MID, 0, -14);
        make_clean_btn(list_container_, "查看已下载", kSurface, kSurfHi, kText, &font_ui_14,
                       160, 42, on_ui_btn, this, BtnAct::TabOffline, nullptr, 15);
        update_downloads(media::MusicDownloader::get_instance().status());
        return;
    }

    auto add_song_row = [&](int idx, const OnlineSong &s, lv_event_cb_t click_cb, lv_event_cb_t dl_cb,
                            bool current_local = false, int display_num = -1, const char *sub_prefix = nullptr) -> lv_obj_t * {
        const bool cur = current_local || (!queue_tab && active_is_online_ && current_online_.id == s.id && s.id > 0);
        lv_obj_t *row = lv_obj_create(list_container_);
        const uint32_t row_bg = tab_ == Tab::Offline ? 0x1A2525 : tab_ == Tab::Recent ? 0x211D2D :
                                tab_ == Tab::Queue ? 0x21222B : 0x241E25;
        watch_ui::style_card(row, cur ? kPlayingRow : row_bg, 15, 0);
        watch_ui::attach_press_style(row, kSurfHi);
        lv_obj_set_size(row, 236, song_cards ? song_row_h : 58);
        lv_obj_add_flag(row, LV_OBJ_FLAG_CLICKABLE);
        lv_obj_set_user_data(row, reinterpret_cast<void *>(static_cast<intptr_t>(idx)));
        if (click_cb) lv_obj_add_event_cb(row, click_cb, LV_EVENT_SHORT_CLICKED, this);

        if (song_cards) {
            if (!queue_tab) lv_obj_add_event_cb(row, on_liked_track_hold, LV_EVENT_LONG_PRESSED, this);
            auto *number = lv_label_create(row);
            lv_obj_set_style_text_font(number, &font_ui_14, 0);
            lv_obj_set_style_text_color(number, col(cur ? kNeCrimson : kDim), 0);
            lv_obj_set_style_text_align(number, LV_TEXT_ALIGN_CENTER, 0);
            lv_obj_set_width(number, 36);
            const int num = display_num > 0 ? display_num : (idx + 1);
            lv_label_set_text_fmt(number, "%02d", num);
            lv_obj_align(number, LV_ALIGN_LEFT_MID, 4, 0);
            if (cur) {
                watch_ui::create_accent_stripe(row, 26, kNeRed, 4);
            } else {
                lv_obj_set_style_border_width(row, 1, 0);
                lv_obj_set_style_border_color(row, col(0x30262D), 0);
                lv_obj_set_style_border_side(row, LV_BORDER_SIDE_BOTTOM, 0);
            }
        } else if (cur) {
            watch_ui::create_accent_stripe(row, 26, kNeRed, 8);
        }

        const auto *title_font = &font_ui_20;
        const std::string clean_t = watch_ui::sanitize_text(s.title, title_font);
        const std::string clean_a = watch_ui::sanitize_text(s.artist, &font_ui_14);
        lv_obj_t *tl = lv_label_create(row);
        lv_obj_set_style_text_font(tl, title_font, 0);
        lv_obj_set_style_text_color(tl, col(cur ? kNeCrimson : kText), 0);
        lv_obj_set_width(tl, song_cards ? 183 : (dl_cb ? 164 : 198));
        lv_label_set_long_mode(tl, song_cards ? LV_LABEL_LONG_SCROLL_CIRCULAR : LV_LABEL_LONG_DOT);
        lv_label_set_text(tl, clean_t.empty() ? "未知歌曲" : clean_t.c_str());
        lv_obj_set_pos(tl, song_cards ? 46 : (cur ? 18 : 12), song_cards ? 4 : 6);

        lv_obj_t *al = lv_label_create(row);
        lv_obj_set_style_text_font(al, &font_ui_14, 0);
        lv_obj_set_style_text_color(al, col(kSub), 0);
        lv_obj_set_width(al, song_cards ? 183 : (dl_cb ? 164 : 198));
        lv_label_set_long_mode(al, song_cards ? LV_LABEL_LONG_SCROLL_CIRCULAR : LV_LABEL_LONG_DOT);
        std::string sub = clean_a.empty() ? "网易云音乐" : clean_a;
        if (sub_prefix && *sub_prefix) sub = std::string(sub_prefix) + sub;
        else if (s.fee == 1) sub = "[VIP] " + sub;
        lv_label_set_text(al, sub.c_str());
        lv_obj_set_pos(al, song_cards ? 46 : (cur ? 18 : 12), song_cards ? 30 : 32);

        if (!dl_cb) return row;
        const bool dl = is_song_downloaded(s.title, s.artist);
        const auto dl_st = media::MusicDownloader::get_instance().status();
        const bool dl_active = !dl && dl_st.state == media::DownloadState::Downloading && dl_st.song_name == s.title;
        lv_obj_t *dlb = make_clean_btn(row, dl ? WI_CHECK : WI_SAVE,
                                       dl ? kNeGreen : (dl_active ? 0x2563EB : kSurfHi), kBorder, kText, &font_icons,
                                       32, 32, dl_cb, this, BtnAct::Back, nullptr, 16);
        lv_obj_set_user_data(dlb, reinterpret_cast<void *>(static_cast<uintptr_t>(idx)));
        lv_obj_align(dlb, LV_ALIGN_RIGHT_MID, -10, 0);
        return row;
    };

    if (tab_ == Tab::Queue) {
        struct QueueEntry {
            int click_idx = 0;
            OnlineSong song{};
            bool is_current = false;
            bool clickable = true;
            const char *prefix = nullptr;
        };
        std::vector<QueueEntry> entries;
        auto push_next_songs = [&] {
            if (playing_queued_song_) {
                entries.push_back({0, current_online_, true, false, "[插播] "});
            }
            for (int i = 0; i < static_cast<int>(next_songs_.size()); ++i) {
                entries.push_back({-i - 1, next_songs_[i], false, true, "[下一首] "});
            }
        };

        const bool online_queue = active_is_online_ && (!playing_queued_song_ || pre_queue_online_);
        const bool liked_preview = !online_queue && current_local_.url.empty() && !liked_songs_.empty();
        if (!online_queue && !liked_preview && current_local_.url.starts_with("file://sdcard/") && !storage::sd_ready()) {
            add_info(storage::sd_unavailable_message());
            return;
        }
        const bool windowed_liked = online_queue && !using_liked_queue_ && !using_playlist_queue_ &&
                                    voice_liked_total_ > 0 && play_mode_ != PlayMode::Shuffle;
        const int base_offset = windowed_liked ? voice_liked_offset_ :
            (online_queue && using_playlist_queue_ ? active_playlist_base_ : 0);
        int total_count = 0;
        bool has_more_remote = false;
        bool has_prev_remote = false;
        bool remote_loading = queue_anchoring_ || queue_window_loading_;

        if (online_queue || liked_preview) {
            const auto &songs = active_songs_.empty() || liked_preview ? liked_songs_ : active_songs_;
            const auto order = playback_order(static_cast<int>(songs.size()));
            const auto current_it = std::find(order.begin(), order.end(), active_idx_);
            entries.reserve(order.size() + next_songs_.size() + 1);
            if (current_it == order.end()) push_next_songs();
            for (int i : order) {
                const bool is_cur = !playing_queued_song_ && active_is_online_ && i == active_idx_;
                entries.push_back({i, songs[i], is_cur, true, nullptr});
                if (i == active_idx_) push_next_songs();
            }
            const int extra = static_cast<int>(next_songs_.size()) + (playing_queued_song_ ? 1 : 0);
            if (windowed_liked) {
                total_count = std::max(voice_liked_total_, voice_liked_offset_ + static_cast<int>(songs.size())) + extra;
                has_more_remote = (voice_liked_offset_ + static_cast<int>(songs.size())) < voice_liked_total_;
                has_prev_remote = voice_liked_offset_ > 0;
                remote_loading = remote_loading || voice_liked_loading_;
            } else if (using_liked_queue_ || liked_preview) {
                total_count = std::max(liked_total_, static_cast<int>(songs.size())) + extra;
                has_more_remote = liked_has_more_;
                remote_loading = remote_loading || liked_loading_;
            } else if (using_playlist_queue_) {
                total_count = std::max(active_playlist_total_, static_cast<int>(songs.size())) + extra;
                has_more_remote = active_playlist_has_more_;
                has_prev_remote = active_playlist_base_ > 0;
                remote_loading = remote_loading || pl_tracks_loading_;
            } else {
                total_count = static_cast<int>(entries.size());
            }
        } else {
            constexpr std::string_view prefix = "file://sdcard/music/netease/";
            const bool downloaded = current_local_.url.starts_with(prefix);
            std::vector<int> tracks;
            for (int i = 0; i < static_cast<int>(offline_songs_.size()); ++i) {
                if (current_local_.url.empty() || offline_songs_[i].url.starts_with(prefix) == downloaded) tracks.push_back(i);
            }
            const auto order = playback_order(static_cast<int>(tracks.size()));
            const auto selected = std::find(tracks.begin(), tracks.end(), active_idx_);
            const auto current_it = selected == tracks.end() ? order.end()
                : std::find(order.begin(), order.end(), static_cast<int>(selected - tracks.begin()));
            entries.reserve(order.size() + next_songs_.size() + 1);
            if (current_it == order.end()) push_next_songs();
            for (int pos : order) {
                const int i = tracks[pos];
                const auto &track = offline_songs_[i];
                const bool is_cur = !playing_queued_song_ && !active_is_online_ && i == active_idx_;
                entries.push_back({i, {.title = track.title, .artist = track.artist, .album = {}}, is_cur, true, nullptr});
                if (i == active_idx_) push_next_songs();
            }
            total_count = static_cast<int>(entries.size());
        }

        const int loaded_size = static_cast<int>(entries.size());
        int current_pos = -1;
        for (int i = 0; i < loaded_size; ++i) {
            if (entries[i].is_current) {
                current_pos = i;
                break;
            }
        }
        if (queue_focus_current_) {
            queue_view_start_ = current_pos >= 0 ? (current_pos / kLikedRows) * kLikedRows : 0;
        }
        const int max_start = loaded_size > 0 ? ((loaded_size - 1) / kLikedRows) * kLikedRows : 0;
        queue_view_start_ = std::clamp((queue_view_start_ / kLikedRows) * kLikedRows, 0, max_start);
        const int end = std::min(loaded_size, queue_view_start_ + kLikedRows);

        const char *mode_txt = play_mode_ == PlayMode::SingleLoop ? "单曲循环"
                             : (play_mode_ == PlayMode::Shuffle ? "随机播放" : "列表循环");
        if (total_count > 0) {
            lv_label_set_text_fmt(liked_meta_, "共 %d 首 · %s", total_count, mode_txt);
            lv_obj_align(liked_meta_, LV_ALIGN_TOP_MID, 0, 77);
            lv_obj_remove_flag(liked_meta_, LV_OBJ_FLAG_HIDDEN);
        }

        for (int pos = queue_view_start_; pos < end; ++pos) {
            const auto &ent = entries[pos];
            const char *prefix = ent.prefix ? ent.prefix : offline_prefix_for(ent.song);
            lv_obj_t *row = add_song_row(ent.click_idx, ent.song, ent.clickable ? on_queue_track_click : nullptr,
                                         nullptr, ent.is_current, base_offset + pos + 1, prefix);
            if (ent.is_current) queue_current_row_ = row;
        }
        if (remote_loading) add_info(queue_anchoring_ ? "正在定位当前歌曲…" : "正在加载…");
        else if (loaded_size == 0) add_info(offline ? "暂无已保存的播放队列" : "播放队列为空");

        const int pages = (std::max(total_count, base_offset + loaded_size) + kLikedRows - 1) / kLikedRows;
        if (pages > 1) {
            const int cur_page = std::clamp((base_offset + queue_view_start_) / kLikedRows + 1, 1, pages);
            lv_obj_set_flag(liked_prev_, LV_OBJ_FLAG_HIDDEN,
                            remote_loading || (queue_view_start_ == 0 && !has_prev_remote));
            lv_obj_set_flag(liked_next_, LV_OBJ_FLAG_HIDDEN,
                            remote_loading || (end >= loaded_size && !has_more_remote));
            lv_label_set_text_fmt(liked_page_lbl_, "%d / %d", cur_page, pages);
            lv_obj_center(liked_page_lbl_);
            lv_obj_remove_flag(liked_nav_, LV_OBJ_FLAG_HIDDEN);
        }
        return;
    }

    if (tab_ == Tab::Recent) {
        if (recent_plays_.empty()) add_info("暂无播放记录");
        for (int i = 0; i < static_cast<int>(recent_plays_.size()); ++i) {
            add_song_row(i, recent_plays_[i], on_list_track_click, on_list_dl_click,
                         false, -1, offline_prefix_for(recent_plays_[i]));
        }
        return;
    }

    if (tab_ == Tab::Playlist || tab_ == Tab::Charts) {
        if (confirmed_unbound) {
            add_info("使用在线歌单和同步功能需要绑定云端", kSub);
            make_clean_btn(list_container_, "去绑定云端", kNeRed, kNeRedPress, kText, &font_ui_14,
                           156, 36, on_ui_btn, this, BtnAct::OpenBind, nullptr, 18);
            make_clean_btn(list_container_, "听已下载歌曲", kSurface, kSurfHi, kText, &font_ui_14,
                           156, 34, on_ui_btn, this, BtnAct::TabOffline, nullptr, 17);
            update_now_playing_pill();
            return;
        }
        if (!logged_in_) {
            if (offline) {
                add_info("当前无网络，请联网后登录网易云", kSub);
                make_clean_btn(list_container_, "听已下载歌曲", kNeRed, kNeRedPress, kText, &font_ui_14,
                               168, 38, on_ui_btn, this, BtnAct::TabOffline, nullptr, 19);
            } else if (!bound) {
                add_info("正在连接云端...", kSub);
                make_clean_btn(list_container_, "听已下载歌曲", kSurface, kSurfHi, kText, &font_ui_14,
                               168, 36, on_ui_btn, this, BtnAct::TabOffline, nullptr, 18);
            } else if (status_loading_) {
                add_info("正在同步网易云账号...", kSub);
            } else {
                add_info(last_error_.empty() ? "扫码登录即可听喜欢的歌单" : last_error_.c_str(), kSub);
                make_clean_btn(list_container_, "扫码登录网易云", kNeRed, kNeRedPress, kText, &font_ui_14,
                               168, 38, on_ui_btn, this, BtnAct::StartQr, nullptr, 19);
                make_clean_btn(list_container_, "刷新登录状态", kSurface, kSurfHi, kText, &font_ui_14,
                               168, 34, on_ui_btn, this, BtnAct::RefreshStatus, nullptr, 17);
            }
            update_now_playing_pill();
            return;
        }

        if (tab_ != Tab::Charts && pl_src_ == PlaylistSource::Liked) {
            const int size = static_cast<int>(liked_songs_.size());
            const int end = std::min(size, liked_view_start_ + kLikedRows);
            if (liked_total_ > 0) {
                lv_label_set_text_fmt(liked_meta_, offline ? "%d 首 · 离线缓存" : "%d 首", liked_total_);
                lv_obj_align(liked_meta_, LV_ALIGN_TOP_MID, 0, 77);
                lv_obj_remove_flag(liked_meta_, LV_OBJ_FLAG_HIDDEN);
            }
            for (int i = liked_view_start_; i < end; ++i) {
                add_song_row(i, liked_songs_[i], on_list_track_click, nullptr,
                             false, -1, offline_prefix_for(liked_songs_[i]));
            }
            if (liked_loading_) add_info("正在加载…");
            else if (size == 0 && offline) {
                add_info("当前无网络，暂无已缓存歌单");
                make_clean_btn(list_container_, "听已下载歌曲", kSurface, kSurfHi, kText, &font_ui_14,
                               156, 34, on_ui_btn, this, BtnAct::TabOffline, nullptr, 17);
            } else if (!last_error_.empty()) add_info(last_error_.c_str());
            else if (size == 0 && !liked_has_more_) add_info("暂无我喜欢的音乐");
            const int pages = (std::max(liked_total_, size) + kLikedRows - 1) / kLikedRows;
            if (pages > 1) {
                lv_obj_set_flag(liked_prev_, LV_OBJ_FLAG_HIDDEN, liked_view_start_ == 0);
                lv_obj_set_flag(liked_next_, LV_OBJ_FLAG_HIDDEN, liked_loading_ || (end >= size && !liked_has_more_));
                lv_label_set_text_fmt(liked_page_lbl_, "%d / %d", liked_view_start_ / kLikedRows + 1, pages);
                lv_obj_center(liked_page_lbl_);
                lv_obj_remove_flag(liked_nav_, LV_OBJ_FLAG_HIDDEN);
            }
        } else if (tab_ != Tab::Charts && pl_src_ == PlaylistSource::Daily) {
            if (daily_loading_ && daily_songs_.empty()) {
                add_info("正在加载每日推荐...", kSub);
            } else if (daily_songs_.empty()) {
                add_info(offline ? "当前无网络，每日推荐需要联网"
                                 : (last_error_.empty() ? "暂无每日推荐歌曲" : last_error_.c_str()), kSub);
                if (offline) {
                    make_clean_btn(list_container_, "听已下载歌曲", kSurface, kSurfHi, kText, &font_ui_14,
                                   156, 34, on_ui_btn, this, BtnAct::TabOffline, nullptr, 17);
                }
            } else {
                const int size = static_cast<int>(daily_songs_.size());
                const int start = std::min(daily_view_start_, (size - 1) / kLikedRows * kLikedRows);
                const int end = std::min(size, start + kLikedRows);
                daily_view_start_ = start;
                for (int i = start; i < end; ++i) {
                    add_song_row(i, daily_songs_[i], on_list_track_click, nullptr,
                                 false, -1, offline_prefix_for(daily_songs_[i]));
                }
                if (size > kLikedRows) {
                    lv_obj_set_flag(liked_prev_, LV_OBJ_FLAG_HIDDEN, start == 0);
                    lv_obj_set_flag(liked_next_, LV_OBJ_FLAG_HIDDEN, end == size);
                    lv_label_set_text_fmt(liked_page_lbl_, "%d / %d", start / kLikedRows + 1, (size + kLikedRows - 1) / kLikedRows);
                    lv_obj_center(liked_page_lbl_);
                    lv_obj_remove_flag(liked_nav_, LV_OBJ_FLAG_HIDDEN);
                }
            }
        } else if (tab_ == Tab::Charts || pl_src_ == PlaylistSource::UserPlaylists) {
            const bool chart_tab = tab_ == Tab::Charts;
            const auto &lists = chart_tab ? charts_ : user_playlists_;
            if ((chart_tab ? charts_loading_ : playlists_loading_) && lists.empty()) {
                add_info("正在获取歌单列表...", kSub);
            } else if (lists.empty()) {
                const char *fallback = offline ? (chart_tab ? "当前无网络，排行榜需要联网" : "当前无网络，我的歌单需要联网")
                                               : (chart_tab ? "暂无排行榜" : "暂无歌单");
                add_info(offline || last_error_.empty() ? fallback : last_error_.c_str(), kSub);
                if (offline) {
                    make_clean_btn(list_container_, "听已下载歌曲", kSurface, kSurfHi, kText, &font_ui_14,
                                   156, 34, on_ui_btn, this, BtnAct::TabOffline, nullptr, 17);
                }
            } else {
                for (int i = 0; i < static_cast<int>(lists.size()); ++i) {
                    const auto &pl = lists[i];
                    lv_obj_t *row = lv_obj_create(list_container_);
                    watch_ui::style_card(row, kSurface, 16, 0);
                    watch_ui::attach_press_style(row, kSurfHi);
                    lv_obj_set_size(row, 236, 48);
                    lv_obj_add_flag(row, LV_OBJ_FLAG_CLICKABLE);
                    lv_obj_set_user_data(row, reinterpret_cast<void *>(static_cast<uintptr_t>(i)));
                    lv_obj_add_event_cb(row, on_playlist_click, LV_EVENT_SHORT_CLICKED, this);

                    const std::string cname = watch_ui::sanitize_text(pl.name, &font_ui_14);
                    lv_obj_t *nl = lv_label_create(row);
                    lv_obj_set_style_text_font(nl, &font_ui_14, 0);
                    lv_obj_set_style_text_color(nl, col(kText), 0);
                    lv_obj_set_width(nl, 176);
                    lv_label_set_long_mode(nl, LV_LABEL_LONG_DOT);
                    lv_label_set_text(nl, cname.empty() ? "歌单" : cname.c_str());
                    lv_obj_set_pos(nl, 12, 6);

                    char cnt[28];
                    snprintf(cnt, sizeof(cnt), "%d 首", pl.track_count);
                    lv_obj_t *cl = lv_label_create(row);
                    lv_obj_set_style_text_font(cl, &font_ui_14, 0);
                    lv_obj_set_style_text_color(cl, col(kSub), 0);
                    lv_label_set_text(cl, cnt);
                    lv_obj_set_pos(cl, 12, 26);

                    lv_obj_t *chev = lv_label_create(row);
                    lv_obj_set_style_text_font(chev, &font_icons, 0);
                    lv_obj_set_style_text_color(chev, col(kSub), 0);
                    lv_label_set_text(chev, WI_CHEV_R);
                    lv_obj_align(chev, LV_ALIGN_RIGHT_MID, -10, 0);
                }
            }
        } else {
            lv_obj_t *hdr_row = lv_obj_create(list_container_);
            lv_obj_remove_style_all(hdr_row);
            lv_obj_set_size(hdr_row, 236, 28);
            make_clean_btn(hdr_row, "返回", kSurfHi, kBorder, kText, &font_ui_14, 48, 26,
                           on_ui_btn, this, BtnAct::BackPlaylists, nullptr, 13);
            lv_obj_t *pname = lv_label_create(hdr_row);
            lv_obj_set_style_text_font(pname, &font_ui_14, 0);
            lv_obj_set_style_text_color(pname, col(kText), 0);
            lv_obj_set_width(pname, 176);
            lv_label_set_long_mode(pname, LV_LABEL_LONG_DOT);
            const std::string cpn = watch_ui::sanitize_text(selected_pl_name_, &font_ui_14);
            lv_label_set_text(pname, cpn.empty() ? "歌单详情" : cpn.c_str());
            lv_obj_set_pos(pname, 56, 4);

            if (pl_tracks_loading_ && pl_tracks_.empty()) {
                add_info("正在加载歌单曲目...", kSub);
            } else if (pl_tracks_.empty()) {
                add_info(offline ? "当前无网络，需联网加载歌单"
                                 : (last_error_.empty() ? "歌单暂无歌曲" : last_error_.c_str()), kSub);
            } else {
                for (int i = 0; i < static_cast<int>(pl_tracks_.size()); ++i) {
                    add_song_row(i, pl_tracks_[i], on_list_track_click, on_list_dl_click,
                                 false, -1, offline_prefix_for(pl_tracks_[i]));
                }
                if (pl_has_more_) {
                    make_clean_btn(list_container_, pl_tracks_loading_ ? "加载中..." : "加载更多",
                                   kSurfHi, kBorder, kText, &font_ui_14, 152, 34,
                                   on_ui_btn, this, BtnAct::LoadMorePl, nullptr, 17);
                }
            }
        }
        update_now_playing_pill();
        return;
    }

    if (tab_ == Tab::Search) {
        if (offline) {
            add_info("当前无网络，搜歌需要联网", kSub);
            make_clean_btn(list_container_, "听已下载歌曲", kSurface, kSurfHi, kText, &font_ui_14,
                           168, 36, on_ui_btn, this, BtnAct::TabOffline, nullptr, 18);
            update_now_playing_pill();
            return;
        }
        if (confirmed_unbound) {
            add_info("请先绑定云端使用网易云搜歌", kSub);
            make_clean_btn(list_container_, "去绑定云端", kNeRed, kNeRedPress, kText,
                           &font_ui_14, 168, 36, on_ui_btn, this, BtnAct::OpenBind, nullptr, 18);
            update_now_playing_pill();
            return;
        }
        if (!bound) {
            add_info("正在连接云端...", kSub);
            make_clean_btn(list_container_, "听已下载歌曲", kSurface, kSurfHi, kText,
                           &font_ui_14, 168, 36, on_ui_btn, this, BtnAct::TabOffline, nullptr, 18);
            update_now_playing_pill();
            return;
        }
        if (!logged_in_) {
            add_info("请先扫码登录网易云账号", kSub);
            make_clean_btn(list_container_, "扫码登录网易云", kNeRed, kNeRedPress, kText,
                           &font_ui_14, 168, 36, on_ui_btn, this, BtnAct::StartQr, nullptr, 18);
            update_now_playing_pill();
            return;
        }

        lv_obj_t *hero = lv_obj_create(list_container_);
        watch_ui::style_card(hero, kSurface, 18, 0);
        lv_obj_set_size(hero, 236, 114);
        lv_obj_remove_flag(hero, LV_OBJ_FLAG_SCROLLABLE);

        voice_ring_ = lv_obj_create(hero);
        lv_obj_remove_style_all(voice_ring_);
        lv_obj_set_size(voice_ring_, 72, 72);
        lv_obj_align(voice_ring_, LV_ALIGN_TOP_MID, 0, 8);
        lv_obj_set_style_radius(voice_ring_, LV_RADIUS_CIRCLE, 0);
        lv_obj_set_style_border_width(voice_ring_, 2, 0);
        lv_obj_set_style_border_color(voice_ring_, col(kNeRed), 0);
        lv_obj_set_style_border_opa(voice_ring_, LV_OPA_40, 0);
        lv_obj_set_style_bg_opa(voice_ring_, LV_OPA_TRANSP, 0);
        lv_obj_remove_flag(voice_ring_, LV_OBJ_FLAG_CLICKABLE);

        voice_btn_ = make_clean_btn(hero, nullptr, kNeRed, kNeRedPress, kText, &font_ui_14,
                                    58, 58, on_ui_btn, this, BtnAct::StartVoiceTap, nullptr, 29);
        lv_obj_align(voice_btn_, LV_ALIGN_TOP_MID, 0, 15);
        lv_obj_add_event_cb(voice_btn_, [](lv_event_t *e) {
            auto *self = static_cast<ScreenNetease *>(lv_event_get_user_data(e));
            if (!self) return;
            const auto code = lv_event_get_code(e);
            if (code == LV_EVENT_PRESSED) self->start_voice_search_hold();
            else if (code == LV_EVENT_RELEASED || code == LV_EVENT_PRESS_LOST) self->release_voice_search_hold();
        }, LV_EVENT_ALL, this);

        for (int i = 0; i < 5; ++i) {
            static constexpr int kH[5] = {10, 18, 24, 18, 10};
            voice_bars_[i] = lv_obj_create(voice_btn_);
            lv_obj_remove_style_all(voice_bars_[i]);
            lv_obj_set_size(voice_bars_[i], 4, kH[i]);
            lv_obj_set_style_radius(voice_bars_[i], 2, 0);
            lv_obj_set_style_bg_color(voice_bars_[i], col(kText), 0);
            lv_obj_set_style_bg_opa(voice_bars_[i], LV_OPA_COVER, 0);
            lv_obj_align(voice_bars_[i], LV_ALIGN_CENTER, (i - 2) * 8, 0);
            lv_obj_remove_flag(voice_bars_[i], LV_OBJ_FLAG_CLICKABLE);
        }

        voice_status_lbl_ = lv_label_create(hero);
        lv_obj_set_style_text_font(voice_status_lbl_, &font_ui_14, 0);
        lv_obj_set_style_text_color(voice_status_lbl_, col(kSub), 0);
        lv_obj_set_width(voice_status_lbl_, 210);
        lv_label_set_long_mode(voice_status_lbl_, LV_LABEL_LONG_DOT);
        lv_obj_set_style_text_align(voice_status_lbl_, LV_TEXT_ALIGN_CENTER, 0);
        lv_label_set_text(voice_status_lbl_, "按住麦克风说出歌名");
        lv_obj_align(voice_status_lbl_, LV_ALIGN_BOTTOM_MID, 0, -10);

        lv_obj_t *row_btns = lv_obj_create(list_container_);
        lv_obj_remove_style_all(row_btns);
        lv_obj_set_size(row_btns, 236, 36);
        lv_obj_t *hw = make_clean_btn(row_btns, "手写搜歌", kSurface, kSurfHi, kText, &font_ui_14,
                                      114, 34, on_ui_btn, this, BtnAct::OpenHwSearch, nullptr, 17);
        lv_obj_set_pos(hw, 0, 1);
        lv_obj_t *py = make_clean_btn(row_btns, "拼音搜歌", kSurface, kSurfHi, kText, &font_ui_14,
                                      114, 34, on_ui_btn, this, BtnAct::OpenPinyinSearch, nullptr, 17);
        lv_obj_set_pos(py, 122, 1);

        if (!recent_searches_.empty()) {
            add_info("最近搜索", kDim);
            for (int i = 0; i < static_cast<int>(recent_searches_.size()); ++i) {
                const std::string cq = watch_ui::sanitize_text(recent_searches_[i], &font_ui_14);
                make_clean_btn(list_container_, cq.c_str(), kSurface, kSurfHi, kText, &font_ui_14,
                               210, 34, on_recent_click, this, BtnAct::Back, nullptr, 17)
                    ;
                /* Set exact recent index user_data on the child we just added */
                lv_obj_t *btn = lv_obj_get_child(list_container_, -1);
                if (btn) lv_obj_set_user_data(btn, reinterpret_cast<void *>(static_cast<uintptr_t>(i)));
            }
        }
        set_voice_ui_state(voice_mode_, voice_status_text_.empty() ? nullptr : voice_status_text_.c_str());
        update_now_playing_pill();
        return;
    }

    if (tab_ == Tab::Offline) {
        lv_obj_t *top = lv_obj_create(list_container_);
        lv_obj_remove_style_all(top);
        lv_obj_set_size(top, 236, 26);
        lv_obj_t *cnt = lv_label_create(top);
        lv_obj_set_style_text_font(cnt, &font_ui_14, 0);
        lv_obj_set_style_text_color(cnt, col(kSub), 0);
        const auto in_list = [this](const LocalSong &s) {
            return s.url.starts_with("file://sdcard/music/netease/") != offline_external_;
        };
        char cbuf[40];
        snprintf(cbuf, sizeof(cbuf), "%s %u 首", offline_external_ ? "外部音乐" : "网易云下载",
                 static_cast<unsigned>(std::count_if(offline_songs_.begin(), offline_songs_.end(), in_list)));
        lv_label_set_text(cnt, cbuf);
        lv_obj_align(cnt, LV_ALIGN_LEFT_MID, 6, 0);

        lv_obj_t *ref = make_clean_btn(top, WI_REFRESH, kSurface, kSurfHi, kSub, &font_icons,
                                       32, 26, on_ui_btn, this, BtnAct::RefreshLocal, nullptr, 13);
        lv_obj_align(ref, LV_ALIGN_RIGHT_MID, 0, 0);

        make_clean_btn(list_container_, offline_external_ ? "查看网易云下载" : "查看外部音乐",
                       kSurface, kSurfHi, kSub, &font_ui_14, 182, 34, on_ui_btn, this,
                       offline_external_ ? BtnAct::OfflineDownloads : BtnAct::OfflineExternal);
        if (std::none_of(offline_songs_.begin(), offline_songs_.end(), in_list)) {
            add_info(offline_external_ ? "暂无外部音乐" : "暂无网易云下载");
        }
        for (int i = 0; i < static_cast<int>(offline_songs_.size()); ++i) {
            const auto &song = offline_songs_[i];
            if (!in_list(song)) continue;
            const bool current = !active_is_online_ && current_local_.url == song.url && !song.url.empty();
            add_song_row(i, OnlineSong{.title = song.title, .artist = song.artist, .album = {}},
                         on_list_track_click, nullptr, current);
        }
        update_now_playing_pill();
        return;
    }

    if (tab_ == Tab::Profile && logged_in_) {
        auto *em = create_netease_emblem(list_container_, 50);
        lv_obj_remove_flag(em, LV_OBJ_FLAG_CLICKABLE);
        auto *nick = lv_label_create(list_container_);
        lv_obj_set_width(nick, 220);
        lv_label_set_long_mode(nick, LV_LABEL_LONG_WRAP);
        lv_obj_set_style_text_align(nick, LV_TEXT_ALIGN_CENTER, 0);
        lv_obj_set_style_text_font(nick, &font_ui_20, 0);
        lv_obj_set_style_text_color(nick, col(kText), 0);
        lv_label_set_text(nick, nickname_.empty() ? "网易云用户" : nickname_.c_str());
        add_info(vip_type_ > 0 ? "黑胶VIP" : "普通账号", vip_type_ > 0 ? kNeGold : kSub);
        if (offline) add_info("当前离线 · 使用已缓存账号", kDim);
        make_clean_btn(list_container_, "退出网易云", 0x44212F, kNeRed, kText, &font_ui_14,
                       168, 42, on_ui_btn, this, BtnAct::ShowLogout, nullptr, 14);
        return;
    }

    const char *account = logged_in_ ? "网易云账号"
                        : confirmed_unbound ? "绑定云端"
                        : offline ? "网易云账号 (离线)"
                        : !bound ? "连接云端中" : "扫码登录";
    const BtnAct account_act = (logged_in_ || offline || bound) ? BtnAct::OpenProfile : BtnAct::OpenBind;
    add_browse_row(WI_MUSIC, account, account_act);
    if (logged_in_) {
        auto *nick = lv_label_create(list_container_);
        lv_obj_set_width(nick, 208);
        lv_label_set_long_mode(nick, LV_LABEL_LONG_WRAP);
        lv_obj_set_style_text_align(nick, LV_TEXT_ALIGN_CENTER, 0);
        lv_obj_set_style_text_font(nick, &font_ui_20, 0);
        lv_obj_set_style_text_color(nick, col(kText), 0);
        lv_label_set_text(nick, nickname_.c_str());
        if (offline) add_info("当前离线 · 显示已缓存账号", kDim);
    }
    add_browse_row(WI_MUSIC, watch_config::get().netease_high_quality ? "音质 · 高" : "音质 · 标准", BtnAct::ToggleQuality);
    if (watch_config::get().netease_high_quality) add_browse_row(WI_REFRESH, "缓存音乐品质", BtnAct::CacheQuality);
    add_browse_row(WI_CLOSE, "清除缓存", BtnAct::ClearCache);
    char size[32];
    snprintf(size, sizeof(size), "%llu KB",
             static_cast<unsigned long long>(cache_bytes_ / 1024));
    add_info(size);
    if (!last_error_.empty()) add_info(last_error_.c_str(), kNeCrimson);

    update_now_playing_pill();
}

void ScreenNetease::rebuild_search_results()
{
    if (!search_res_list_ || !search_res_hdr_lbl_) return;
    lv_obj_clean(search_res_list_);
    const std::string cq = watch_ui::sanitize_text(active_search_query_, &font_ui_14);
    std::string hdr = cq.empty() ? "搜索结果" : ("搜: " + cq);
    lv_label_set_text(search_res_hdr_lbl_, hdr.c_str());

    if (search_loading_) {
        lv_obj_t *l = lv_label_create(search_res_list_);
        lv_obj_set_style_text_font(l, &font_ui_14, 0);
        lv_obj_set_style_text_color(l, col(kSub), 0);
        lv_label_set_text(l, "正在搜索网易云曲库...");
        return;
    }
    if (search_songs_.empty()) {
        lv_obj_t *l = lv_label_create(search_res_list_);
        lv_obj_set_style_text_font(l, &font_ui_14, 0);
        lv_obj_set_style_text_color(l, col(kSub), 0);
        lv_label_set_text(l, last_error_.empty() ? "未找到相关歌曲" : last_error_.c_str());
        return;
    }
    for (int i = 0; i < static_cast<int>(search_songs_.size()); ++i) {
        const auto &s = search_songs_[i];
        const bool cur = active_is_online_ && current_online_.id == s.id;
        const bool dl = is_song_downloaded(s.title, s.artist);
        lv_obj_t *row = lv_obj_create(search_res_list_);
        watch_ui::style_card(row, cur ? kPlayingRow : 0x20232E, 16, cur ? 0x661624 : 0);
        watch_ui::attach_press_style(row, kSurfHi);
        lv_obj_set_size(row, 236, 58);
        lv_obj_add_flag(row, LV_OBJ_FLAG_CLICKABLE);
        lv_obj_set_user_data(row, reinterpret_cast<void *>(static_cast<uintptr_t>(i)));
        lv_obj_add_event_cb(row, on_search_track_click, LV_EVENT_SHORT_CLICKED, this);

        const std::string ct = watch_ui::sanitize_text(s.title, &font_ui_20);
        const std::string ca = watch_ui::sanitize_text(s.artist, &font_ui_14);
        lv_obj_t *tl = lv_label_create(row);
        lv_obj_set_style_text_font(tl, &font_ui_20, 0);
        lv_obj_set_style_text_color(tl, col(cur ? kNeCrimson : kText), 0);
        lv_obj_set_size(tl, 164, 24);
        lv_label_set_long_mode(tl, LV_LABEL_LONG_DOT);
        lv_label_set_text(tl, ct.empty() ? "未知歌曲" : ct.c_str());
        lv_obj_set_pos(tl, 12, 6);

        lv_obj_t *al = lv_label_create(row);
        lv_obj_set_style_text_font(al, &font_ui_14, 0);
        lv_obj_set_style_text_color(al, col(kSub), 0);
        lv_obj_set_size(al, 164, 18);
        lv_label_set_long_mode(al, LV_LABEL_LONG_DOT);
        lv_label_set_text(al, ca.empty() ? "网易云音乐" : ca.c_str());
        lv_obj_set_pos(al, 12, 32);

        lv_obj_t *dlb = make_clean_btn(row, dl ? WI_CHECK : WI_SAVE, dl ? kNeGreen : kSurfHi,
                                       kBorder, kText, &font_icons, 32, 32,
                                       on_search_dl_click, this, BtnAct::Back, nullptr, 16);
        lv_obj_set_user_data(dlb, reinterpret_cast<void *>(static_cast<uintptr_t>(i)));
        lv_obj_align(dlb, LV_ALIGN_RIGHT_MID, -10, 0);
    }
}

void ScreenNetease::update_heart_icon(bool liked)
{
    if (!heart_buf_ || !like_img_) return;
    if (!heart_drawn_valid_ || heart_drawn_liked_ != liked) {
        heart_drawn_valid_ = true;
        heart_drawn_liked_ = liked;
        lv_image_set_src(like_img_, &heart_dsc_[liked ? 1 : 0]);
    }
}

void ScreenNetease::refresh_current_favorite()
{
    const int64_t id = current_online_.id;
    const bool anchor = using_liked_queue_ && active_idx_ < 0 && !playing_queued_song_;
    if (!active_is_online_ || id <= 0 || !logged_in_ || (!status_received_ && !anchor) ||
        status_loading_ || liked_loading_ || like_pending_id_ > 0 || buffering_ || player_resolving_ ||
        !watch_cloud::CloudClient::get_instance().snapshot().connected) return;
    const int64_t now = esp_timer_get_time();
    if (id == liked_check_song_ && now < liked_check_due_us_) return;
    liked_check_song_ = id;
    liked_check_due_us_ = now + 10000000LL;
    const auto request = ++liked_check_generation_;
    const auto gen = req_gen_;
    const auto generation = gen->load(std::memory_order_acquire);
    const int64_t uid = ne_uid_;
    if (anchor) {
        queue_anchoring_ = true;
        if (is_active_.load(std::memory_order_acquire) && view_ == View::Menu && tab_ == Tab::Queue) {
            rebuild_active_tab();
        }
    }
    const bool posted = Display::get_instance().post_backend_task([this, gen, generation, request, uid, id, anchor] {
        if (gen->load(std::memory_order_acquire) != generation) return;
        std::vector<OnlineSong> page;
        int offset = 0, total = 0;
        bool ok = false, liked = false;
        if (anchor) {
            std::string error;
            page = query_catalog({}, error, 0, id, &offset, &total);
            ok = error.empty();
            liked = std::any_of(page.begin(), page.end(), [id](const OnlineSong &song) { return song.id == id; });
        } else {
            liked = !order_local_favorites({id}, &ok).empty();
        }
        if (!ok && !anchor) return;
        Display::get_instance().send_display_task(
            [this, gen, generation, request, uid, id, anchor, ok, liked, offset, total, page = std::move(page)]() mutable {
                if (gen->load(std::memory_order_acquire) != generation || request != liked_check_generation_) return;
                if (anchor) queue_anchoring_ = false;
                if (ne_uid_ != uid || !logged_in_ || !active_is_online_ || current_online_.id != id) {
                    if (anchor && is_active_.load(std::memory_order_acquire) && view_ == View::Menu && tab_ == Tab::Queue) {
                        rebuild_active_tab();
                    }
                    return;
                }
                if (!ok) {
                    if (anchor && is_active_.load(std::memory_order_acquire) && view_ == View::Menu && tab_ == Tab::Queue) {
                        rebuild_active_tab();
                    }
                    return;
                }
                liked_check_due_us_ = esp_timer_get_time() + 60000000LL;
                const bool changed = current_online_.liked != liked;
                set_song_liked_local(id, liked);
                if (changed) save_recent_plays();
                if (liked && !page.empty() && using_liked_queue_ && active_idx_ < 0 && !playing_queued_song_) {
                    active_songs_ = std::move(page);
                    const auto song = std::find_if(active_songs_.begin(), active_songs_.end(),
                        [id](const OnlineSong &item) { return item.id == id; });
                    active_idx_ = song == active_songs_.end() ? -1 : static_cast<int>(song - active_songs_.begin());
                    using_liked_queue_ = false;
                    voice_liked_offset_ = offset;
                    voice_liked_total_ = std::max(total, offset + static_cast<int>(active_songs_.size()));
                    current_liked_global_idx_ = active_idx_ >= 0 ? offset + active_idx_ : -1;
                    save_playback_queue();
                    if (view_ == View::Menu && tab_ == Tab::Queue) {
                        queue_focus_current_ = true;
                        rebuild_active_tab();
                    }
                } else if (anchor && view_ == View::Menu && tab_ == Tab::Queue) {
                    rebuild_active_tab();
                }
            });
    });
    if (!posted && anchor) queue_anchoring_ = false;
}

void ScreenNetease::update_player_ui()
{
    if (!p_title_lbl_ || !p_artist_lbl_) return;
    const std::string &raw_t = active_is_online_ ? current_online_.title : current_local_.title;
    const std::string &raw_a = active_is_online_ ? current_online_.artist : current_local_.artist;
    const std::string clean_t = watch_ui::sanitize_text(raw_t, &font_ui_20);
    const std::string clean_a = watch_ui::sanitize_text(raw_a, &font_ui_14);
    const char *empty_title = status_loading_ || (logged_in_ && liked_loading_) ? "正在载入"
                            : logged_in_ ? "暂无喜欢的歌曲"
                            : !is_network_available() ? "当前无网络" : "登录网易云";
    const char *t_str = clean_t.empty() ? empty_title : clean_t.c_str();
    const char *a_str = clean_a.c_str();
    if (std::strcmp(lv_label_get_text(p_title_lbl_), t_str) != 0) lv_label_set_text(p_title_lbl_, t_str);

    const bool vip = active_is_online_ && current_online_.fee == 1;
    const std::string artist = vip ? std::string("VIP  ") + a_str : a_str;
    if (std::strcmp(lv_label_get_text(p_artist_lbl_), artist.c_str()) != 0) {
        lv_label_set_text(p_artist_lbl_, artist.c_str());
    }

    update_player_lyric_only();

    if (play_btn_lbl_) {
        const char *ic = (play_state_ == 1 || buffering_) ? WI_PAUSE : WI_PLAY;
        if (std::strcmp(lv_label_get_text(play_btn_lbl_), ic) != 0) lv_label_set_text(play_btn_lbl_, ic);
    }

    if (like_btn_) {
        const bool hide_like = !active_is_online_ || current_online_.id <= 0;
        if (lv_obj_has_flag(like_btn_, LV_OBJ_FLAG_HIDDEN) != hide_like) {
            lv_obj_set_flag(like_btn_, LV_OBJ_FLAG_HIDDEN, hide_like);
        }
    }
    if (active_is_online_ && current_online_.id > 0) {
        update_heart_icon(is_song_liked(current_online_.id));
        refresh_current_favorite();
    }
    update_player_progress();
    if (more_open_) set_more_popup(true);
}

void ScreenNetease::update_player_lyric_only()
{
    if (!p_badge_lbl_) return;
    std::string badge;
    uint32_t dur_ms = 0;
    if (interruption_epoch_ && view_ == View::Player && is_active_.load()) {
        const auto snap = media::MusicSession::get_instance().snapshot(false);
        if (snap.session_epoch != interruption_epoch_ || snap.explicitly_stopped ||
                snap.source != media::MusicSource::Netease || snap.state != media::PlayStatus::Idle ||
                !active_is_online_ || current_online_.id != snap.netease_song_id) {
            interruption_epoch_ = 0;
        } else if (!player_resolving_ && !buffering_) {
            badge = "播放中断，点按重试";
            interruption_seen_ = true;
        }
    }
    if (buffering_) {
        char bbuf[28];
        if (buffer_percent_ > 0) snprintf(bbuf, sizeof(bbuf), "缓冲中 %d%%", buffer_percent_);
        else snprintf(bbuf, sizeof(bbuf), "正在缓冲...");
        badge = bbuf;
    } else if (badge.empty() && (player_resolving_ || (!player_note_.empty() && player_note_ != "网易云直连" &&
               player_note_ != "云端代理" && player_note_ != "已缓存" && player_note_ != "已下载"))) {
        badge = watch_ui::sanitize_text(player_note_, &font_ui_14);
    }
    if (badge.empty() && !lyrics_.empty()) {
        const bool show_lyric = lyric_synced_ && active_lyric_idx_ >= 0 &&
                                active_lyric_idx_ < static_cast<int>(lyrics_.size());
        if (show_lyric) {
            badge = watch_ui::sanitize_text(lyrics_[active_lyric_idx_].text, &font_ui_14);
            dur_ms = lyric_line_duration_ms(active_lyric_idx_);
        } else {
            badge = "查看歌词";
        }
    }
    if (lv_obj_has_flag(p_badge_lbl_, LV_OBJ_FLAG_HIDDEN) != badge.empty()) {
        lv_obj_set_flag(p_badge_lbl_, LV_OBJ_FLAG_HIDDEN, badge.empty());
    }
    watch_ui::set_lyric_line(p_badge_lbl_, badge.c_str(), true, dur_ms);
}

void ScreenNetease::update_player_progress()
{
    if (!progress_bar_) return;
    const bool local_file = current_play_url_.starts_with("file://");
    if (lv_obj_has_flag(progress_bar_, LV_OBJ_FLAG_HIDDEN) != !local_file) {
        lv_obj_set_flag(progress_bar_, LV_OBJ_FLAG_HIDDEN, !local_file);
    }
    const bool seekable = can_seek_current_track();
    if (!seekable) progress_dragging_ = false;
    if (seekable != lv_obj_has_flag(progress_bar_, LV_OBJ_FLAG_CLICKABLE)) {
        lv_obj_set_flag(progress_bar_, LV_OBJ_FLAG_CLICKABLE, seekable);
    }
    lv_obj_set_style_bg_opa(progress_bar_, seekable ? LV_OPA_COVER : LV_OPA_TRANSP, LV_PART_KNOB);
    if (!progress_dragging_) {
        const int32_t v = local_duration_ms_ == 0 ? 0
            : static_cast<int32_t>((static_cast<uint64_t>(std::min(local_elapsed_ms_, local_duration_ms_)) * 1000) / local_duration_ms_);
        lv_slider_set_value(progress_bar_, v, LV_ANIM_OFF);
        lv_arc_set_value(playback_ring_, v);
    }
}

bool ScreenNetease::can_seek_current_track() const
{
    return current_play_url_.starts_with("file://") && !buffering_ && local_duration_ms_ > 0 && play_state_ != 0;
}

void ScreenNetease::update_lyrics_ui(bool rebuild_labels)
{
    if (!lyrics_scroll_ || !lyrics_empty_lbl_) return;
    set_lyric_time(lyric_time_lbl_, local_elapsed_ms_, local_duration_ms_);
    const char *icon = (play_state_ == 1 || buffering_) ? WI_PAUSE : WI_PLAY;
    if (lyric_play_lbl_ && std::strcmp(lv_label_get_text(lyric_play_lbl_), icon) != 0) {
        lv_label_set_text(lyric_play_lbl_, icon);
    }
    if (lyrics_hdr_lbl_) {
        const std::string &raw_t = active_is_online_ ? current_online_.title : current_local_.title;
        const std::string ct = watch_ui::sanitize_text(raw_t, &font_ui_14);
        if (ct != lv_label_get_text(lyrics_hdr_lbl_)) lv_label_set_text(lyrics_hdr_lbl_, ct.c_str());
    }

    lv_obj_set_flag(lyrics_empty_lbl_, LV_OBJ_FLAG_HIDDEN, !lyrics_.empty());
    if (lyrics_.empty()) lv_label_set_text(lyrics_empty_lbl_,
        lyric_loading_ ? "正在加载歌词…"
        : lyric_request_failed_ ? (is_network_available() ? "歌词暂时无法加载" : "当前无网络，暂无缓存歌词")
        : lyric_instrumental_ ? "纯音乐" : "暂无歌词");
    if (rebuild_labels) {
        std::fill(std::begin(lyric_rendered_indices_), std::end(lyric_rendered_indices_), -1);
        const int intervals = std::max(0, static_cast<int>(lyrics_.size()) - 1);
        lv_obj_set_height(lyric_spacer_, kLyricViewport + kLyricPitch * intervals);
        lv_obj_update_layout(lyrics_scroll_);
        lyric_target_y_ = -1;
        if (active_lyric_idx_ < 0) lv_obj_scroll_to_y(lyrics_scroll_, 0, LV_ANIM_OFF);
    }
    update_visible_lyrics();
    center_active_lyric();
}

void ScreenNetease::update_visible_lyrics()
{
    const int count = static_cast<int>(lyrics_.size());
    const int middle = (std::max<int32_t>(0, lv_obj_get_scroll_y(lyrics_scroll_)) + kLyricPitch / 2) / kLyricPitch;
    const int first = std::max(0, middle - 3);
    for (int slot = 0; slot < static_cast<int>(std::size(lyric_rows_)); ++slot) {
        const int index = first + slot;
        auto *row = lyric_rows_[slot];
        auto *label = lyric_labels_[slot];
        lv_obj_set_flag(row, LV_OBJ_FLAG_HIDDEN, index >= count);
        if (index >= count) continue;
        lv_obj_set_y(row, (kLyricViewport - kLyricPitch) / 2 + kLyricPitch * index);
        const auto &text = lyrics_[index].text;
        const bool active = lyric_synced_ && active_lyric_idx_ == index;
        const uint32_t color = active ? kText : (std::abs(index - middle) <= 1 ? kLyricNear : kDim);
        if (!lv_color_eq(lv_obj_get_style_text_color(label, LV_PART_MAIN), col(color))) {
            lv_obj_set_style_text_color(label, col(color), LV_PART_MAIN);
        }
        if (lyric_rendered_indices_[slot] != index || lyric_rendered_active_[slot] != active) {
            lv_point_t size{};
            const auto *font = active ? &font_ui_20 : &font_ui_14;
            std::string shown = watch_ui::sanitize_text(text, font);
            lv_text_get_size(&size, shown.c_str(), font, 0, 0, kLyricTextWidth, LV_TEXT_FLAG_NONE);
            if (active && size.y > lv_font_get_line_height(font)) {
                font = &font_ui_14;
                shown = watch_ui::sanitize_text(text, font);
                lv_text_get_size(&size, shown.c_str(), font, 0, 0, kLyricTextWidth, LV_TEXT_FLAG_NONE);
            }
            lv_obj_set_style_text_font(label, font, LV_PART_MAIN);
            lv_obj_set_height(label, std::min<int32_t>(size.y, kLyricPitch));
            lv_label_set_text(label, shown.c_str());
            lyric_rendered_indices_[slot] = index;
            lyric_rendered_active_[slot] = active;
        }
        lv_obj_set_flag(label, LV_OBJ_FLAG_CLICKABLE, lyric_synced_ && can_seek_current_track());
        lv_obj_set_user_data(label, reinterpret_cast<void *>(static_cast<uintptr_t>(index)));
    }
}

void ScreenNetease::center_active_lyric()
{
    if (!lyric_synced_ || active_lyric_idx_ < 0 || active_lyric_idx_ >= static_cast<int>(lyrics_.size()) ||
        esp_timer_get_time() < lyrics_manual_scroll_until_us_) return;
    lyrics_manual_scroll_until_us_ = 0;
    const int target = kLyricPitch * active_lyric_idx_;
    if (target == lyric_target_y_) return;
    lyric_target_y_ = target;
    lv_obj_scroll_to_y(lyrics_scroll_, target, LV_ANIM_ON);
}

void ScreenNetease::set_elapsed_anchor(uint32_t elapsed_ms, bool running)
{
    elapsed_anchor_ms_ = elapsed_ms;
    elapsed_anchor_us_ = esp_timer_get_time();
    elapsed_anchor_running_ = running;
}

uint32_t ScreenNetease::current_playback_elapsed_ms() const
{
    if (elapsed_anchor_running_ && play_state_ == 1 && !buffering_ && !progress_dragging_ && elapsed_anchor_us_ > 0) {
        const int64_t delta_ms = std::clamp<int64_t>((esp_timer_get_time() - elapsed_anchor_us_) / 1000LL, 0LL, 1500LL);
        return elapsed_anchor_ms_ + static_cast<uint32_t>(delta_ms);
    }
    return local_elapsed_ms_;
}

uint32_t ScreenNetease::lyric_line_duration_ms(int idx) const
{
    if (!lyric_synced_ || idx < 0 || idx >= static_cast<int>(lyrics_.size())) return 0;
    if (idx + 1 < static_cast<int>(lyrics_.size()) && lyrics_[idx + 1].time_ms > lyrics_[idx].time_ms) {
        return lyrics_[idx + 1].time_ms - lyrics_[idx].time_ms;
    }
    if (local_duration_ms_ > lyrics_[idx].time_ms) {
        return local_duration_ms_ - lyrics_[idx].time_ms;
    }
    return 0;
}

void ScreenNetease::update_lyric_tick_timer()
{
    const bool want = (play_state_ == 1 && !buffering_ && lyric_synced_ && !lyrics_.empty());
    if (want) {
        if (!lyric_tick_timer_) {
            lyric_tick_timer_ = lv_timer_create([](lv_timer_t *tm) {
                auto *self = static_cast<ScreenNetease *>(lv_timer_get_user_data(tm));
                if (self) self->sync_active_lyric_line();
            }, 80, this);
        } else {
            lv_timer_resume(lyric_tick_timer_);
        }
    } else if (lyric_tick_timer_) {
        lv_timer_pause(lyric_tick_timer_);
    }
}

void ScreenNetease::sync_active_lyric_line()
{
    int next_idx = -1;
    if (!lyrics_.empty()) {
        if (!lyric_synced_) {
            next_idx = 0;
        } else {
            const uint32_t t = current_playback_elapsed_ms() + 180;
            for (int i = 0; i < static_cast<int>(lyrics_.size()); ++i) {
                if (lyrics_[i].time_ms <= t) next_idx = i;
                else break;
            }
        }
    }
    if (next_idx == active_lyric_idx_) return;
    active_lyric_idx_ = next_idx;
    const int64_t sid = active_is_online_ ? current_online_.id : lyric_song_id_;
    const bool liked = (sid > 0) && is_song_liked(sid);
    const std::string line = (lyric_synced_ && next_idx >= 0 && next_idx < static_cast<int>(lyrics_.size()))
                           ? lyrics_[next_idx].text : "";
    const uint32_t dur_ms = line.empty() ? 0u : lyric_line_duration_ms(next_idx);
    media::MusicSession::get_instance().note_netease_meta(sid, liked, line, dur_ms);
    if (is_active_.load(std::memory_order_acquire)) {
        if (view_ == View::Lyrics) update_lyrics_ui(false);
        else if (view_ == View::Player) update_player_lyric_only();
    }
}

void ScreenNetease::ensure_hw_canvas()
{
    if (hw_buf_) return;
    hw_buf_ = static_cast<uint16_t *>(
        heap_caps_malloc(kHwW * kHwH * sizeof(uint16_t), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
    if (!hw_buf_) return;
    std::memset(&hw_dsc_, 0, sizeof(hw_dsc_));
    hw_dsc_.header.magic = LV_IMAGE_HEADER_MAGIC;
    hw_dsc_.header.cf = LV_COLOR_FORMAT_RGB565;
    hw_dsc_.header.w = kHwW;
    hw_dsc_.header.h = kHwH;
    hw_dsc_.header.stride = kHwW * sizeof(uint16_t);
    hw_dsc_.data_size = kHwW * kHwH * sizeof(uint16_t);
    hw_dsc_.data = reinterpret_cast<const uint8_t *>(hw_buf_);
    if (hw_pad_img_) lv_image_set_src(hw_pad_img_, &hw_dsc_);
    clear_hw_pad();
}

void ScreenNetease::free_hw_canvas()
{
    if (hw_recog_timer_) lv_timer_pause(hw_recog_timer_);
    hw_strokes_.clear();
    hw_pen_down_ = false;
    hw_auto_commit_ = false;
    if (hw_buf_) {
        if (hw_pad_img_) lv_image_set_src(hw_pad_img_, nullptr);
        lv_image_cache_drop(&hw_dsc_);
        heap_caps_free(hw_buf_);
        hw_buf_ = nullptr;
        hw_dsc_.data = nullptr;
    }
}

void ScreenNetease::clear_hw_pad()
{
    hw_strokes_.clear();
    hw_pen_down_ = false;
    hw_auto_commit_ = false;
    for (int i = 0; i < 4; ++i) {
        hw_candidates_[i].clear();
        if (hw_cand_btns_[i]) lv_obj_add_flag(hw_cand_btns_[i], LV_OBJ_FLAG_HIDDEN);
    }
    if (hw_hint_lbl_) {
        lv_label_set_text(hw_hint_lbl_, "请在下方手写汉字");
        lv_obj_remove_flag(hw_hint_lbl_, LV_OBJ_FLAG_HIDDEN);
    }
    if (hw_buf_) {
        const uint16_t bg = pack_rgb565(0x11, 0x11, 0x16);
        std::fill_n(hw_buf_, kHwW * kHwH, bg);
        if (hw_pad_img_) lv_obj_invalidate(hw_pad_img_);
    }
}

void ScreenNetease::draw_hw_line(int x0, int y0, int x1, int y1)
{
    if (!hw_buf_) return;
    int dx = std::abs(x1 - x0), sx = x0 < x1 ? 1 : -1;
    int dy = -std::abs(y1 - y0), sy = y0 < y1 ? 1 : -1;
    int err = dx + dy;
    while (true) {
        for (int oy = -1; oy <= 1; ++oy) {
            const int py = y0 + oy;
            if (py < 0 || py >= kHwH) continue;
            for (int ox = -1; ox <= 1; ++ox) {
                const int px = x0 + ox;
                if (px >= 0 && px < kHwW) hw_buf_[py * kHwW + px] = 0xFFFF;
            }
        }
        if (x0 == x1 && y0 == y1) break;
        const int e2 = 2 * err;
        if (e2 >= dy) { err += dy; x0 += sx; }
        if (e2 <= dx) { err += dx; y0 += sy; }
    }
    if (hw_pad_img_) lv_obj_invalidate(hw_pad_img_);
}

void ScreenNetease::schedule_hw_recognize()
{
    if (!hw_recog_timer_) {
        hw_recog_timer_ = lv_timer_create([](lv_timer_t *t) {
            auto *self = static_cast<ScreenNetease *>(lv_timer_get_user_data(t));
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

void ScreenNetease::run_hw_recognize()
{
    if (!is_network_available()) {
        if (hw_hint_lbl_) {
            lv_label_set_text(hw_hint_lbl_, "当前无网络，手写识别需联网");
            lv_obj_remove_flag(hw_hint_lbl_, LV_OBJ_FLAG_HIDDEN);
        }
        show_toast("当前无网络，手写搜歌需联网");
        return;
    }
    if (hw_strokes_.empty() || hw_recognizing_.exchange(true, std::memory_order_acq_rel)) return;
    if (hw_hint_lbl_) {
        lv_label_set_text(hw_hint_lbl_, "识别中...");
        lv_obj_remove_flag(hw_hint_lbl_, LV_OBJ_FLAG_HIDDEN);
    }
    for (int i = 0; i < 4; ++i) {
        if (hw_cand_btns_[i]) lv_obj_add_flag(hw_cand_btns_[i], LV_OBJ_FLAG_HIDDEN);
    }
    auto strokes = hw_strokes_;
    const auto gen_ptr = req_gen_;
    const uint32_t gen = req_gen_->load(std::memory_order_acquire);
    Display::get_instance().post_backend_task([this, gen_ptr, gen, strokes = std::move(strokes)]() {
        auto cands = ime::query_handwriting(strokes, kHwW, kHwH, &font_ui_14);
        Display::get_instance().send_display_task([this, gen_ptr, gen, cands = std::move(cands)]() {
            hw_recognizing_.store(false, std::memory_order_release);
            if (gen_ptr->load(std::memory_order_acquire) != gen ||
                !is_active_.load(std::memory_order_acquire) || view_ != View::HandwritingSearch) {
                return;
            }
            apply_hw_candidates(cands);
        });
    });
}

void ScreenNetease::apply_hw_candidates(const std::vector<std::string> &cands)
{
    int shown = 0;
    for (int i = 0; i < 4; ++i) {
        if (i < static_cast<int>(cands.size()) && !cands[i].empty()) {
            hw_candidates_[i] = cands[i];
            if (hw_cand_lbls_[i]) lv_label_set_text(hw_cand_lbls_[i], cands[i].c_str());
            if (hw_cand_btns_[i]) lv_obj_remove_flag(hw_cand_btns_[i], LV_OBJ_FLAG_HIDDEN);
            ++shown;
        } else {
            hw_candidates_[i].clear();
            if (hw_cand_btns_[i]) lv_obj_add_flag(hw_cand_btns_[i], LV_OBJ_FLAG_HIDDEN);
        }
    }
    hw_auto_commit_ = (shown > 0);
    if (hw_hint_lbl_) {
        if (shown > 0) lv_obj_add_flag(hw_hint_lbl_, LV_OBJ_FLAG_HIDDEN);
        else {
            lv_label_set_text(hw_hint_lbl_, "未识别，请重写");
            lv_obj_remove_flag(hw_hint_lbl_, LV_OBJ_FLAG_HIDDEN);
        }
    }
}

void ScreenNetease::clear_pinyin_buffer()
{
    kb_pinyin_.clear();
    ++*kb_pinyin_gen_;
    if (kb_pinyin_timer_) lv_timer_pause(kb_pinyin_timer_);
    for (int i = 0; i < 5; ++i) {
        py_candidates_[i].clear();
        if (py_cand_btns_[i]) lv_obj_add_flag(py_cand_btns_[i], LV_OBJ_FLAG_HIDDEN);
    }
    if (py_hint_lbl_) {
        lv_label_set_text(py_hint_lbl_, "输入拼音选汉字，或直接搜英文");
        lv_obj_remove_flag(py_hint_lbl_, LV_OBJ_FLAG_HIDDEN);
    }
}

void ScreenNetease::schedule_pinyin_query()
{
    if (!kb_pinyin_timer_) {
        kb_pinyin_timer_ = lv_timer_create([](lv_timer_t *t) {
            auto *self = static_cast<ScreenNetease *>(lv_timer_get_user_data(t));
            lv_timer_pause(t);
            if (self && self->is_active_.load(std::memory_order_acquire) && !self->kb_pinyin_.empty()) {
                self->run_pinyin_query();
            }
        }, 120, this);
    }
    lv_timer_reset(kb_pinyin_timer_);
    lv_timer_resume(kb_pinyin_timer_);
}

void ScreenNetease::run_pinyin_query()
{
    if (kb_pinyin_.empty()) {
        clear_pinyin_buffer();
        return;
    }
    if (!is_network_available()) {
        if (py_hint_lbl_) {
            lv_label_set_text(py_hint_lbl_, "当前无网络，拼音联想需联网");
            lv_obj_remove_flag(py_hint_lbl_, LV_OBJ_FLAG_HIDDEN);
        }
        return;
    }
    if (py_hint_lbl_) {
        lv_label_set_text(py_hint_lbl_, "联想中...");
        lv_obj_remove_flag(py_hint_lbl_, LV_OBJ_FLAG_HIDDEN);
    }
    const auto py_gen_ptr = kb_pinyin_gen_;
    const uint32_t gen = ++*py_gen_ptr;
    const std::string raw = kb_pinyin_;
    Display::get_instance().post_backend_task([this, py_gen_ptr, gen, raw]() {
        auto cands = ime::query_pinyin(raw, &font_ui_14);
        Display::get_instance().send_display_task([this, py_gen_ptr, gen, raw, cands = std::move(cands)]() {
            if (py_gen_ptr->load(std::memory_order_acquire) != gen ||
                !is_active_.load(std::memory_order_acquire) || raw != kb_pinyin_) {
                return;
            }
            apply_pinyin_candidates(cands, raw);
        });
    });
}

void ScreenNetease::apply_pinyin_candidates(const std::vector<std::string> &cands, const std::string &)
{
    int shown = 0;
    for (int i = 0; i < 5; ++i) {
        if (i < static_cast<int>(cands.size()) && !cands[i].empty()) {
            py_candidates_[i] = cands[i];
            if (py_cand_lbls_[i]) lv_label_set_text(py_cand_lbls_[i], cands[i].c_str());
            if (py_cand_btns_[i]) lv_obj_remove_flag(py_cand_btns_[i], LV_OBJ_FLAG_HIDDEN);
            ++shown;
        } else {
            py_candidates_[i].clear();
            if (py_cand_btns_[i]) lv_obj_add_flag(py_cand_btns_[i], LV_OBJ_FLAG_HIDDEN);
        }
    }
    if (py_hint_lbl_) {
        if (shown > 0) lv_obj_add_flag(py_hint_lbl_, LV_OBJ_FLAG_HIDDEN);
        else {
            lv_label_set_text(py_hint_lbl_, "无候选词");
            lv_obj_remove_flag(py_hint_lbl_, LV_OBJ_FLAG_HIDDEN);
        }
    }
}

void ScreenNetease::update_input_bars()
{
    const std::string comb = input_query_ + kb_pinyin_;
    if (hw_query_lbl_) {
        const std::string cw = watch_ui::sanitize_text(input_query_, &font_ui_14);
        lv_label_set_text(hw_query_lbl_, cw.empty() ? "手写输入歌名" : cw.c_str());
        lv_obj_set_style_text_color(hw_query_lbl_, col(cw.empty() ? kSub : kText), 0);
    }
    if (py_query_lbl_) {
        const std::string cp = watch_ui::sanitize_text(comb, &font_ui_14);
        lv_label_set_text(py_query_lbl_, cp.empty() ? "输入拼音或歌名" : cp.c_str());
        lv_obj_set_style_text_color(py_query_lbl_, col(cp.empty() ? kSub : kText), 0);
    }
}

void ScreenNetease::pop_query_utf8()
{
    while (!input_query_.empty()) {
        const unsigned char b = static_cast<unsigned char>(input_query_.back());
        input_query_.pop_back();
        if ((b & 0xC0) != 0x80) break;
    }
    update_input_bars();
}

void ScreenNetease::set_voice_ui_state(int mode, const char *status)
{
    voice_mode_ = mode;
    if (status) voice_status_text_ = status;
    else if (mode == 0) voice_status_text_ = "按住麦克风说出歌名";

    if (voice_btn_) {
        lv_obj_set_style_bg_color(voice_btn_, col(mode == 1 ? kNeCrimson : (mode == 2 ? kSurfHi : kNeRed)), 0);
    }
    if (voice_status_lbl_) {
        const std::string cs = watch_ui::sanitize_text(voice_status_text_, &font_ui_14);
        lv_label_set_text(voice_status_lbl_, cs.c_str());
        lv_obj_set_style_text_color(voice_status_lbl_, col(mode == 1 ? kNeCrimson : kSub), 0);
    }
    if (mode == 1 || mode == 2) {
        if (!voice_timer_) {
            voice_timer_ = lv_timer_create([](lv_timer_t *tm) {
                auto *self = static_cast<ScreenNetease *>(lv_timer_get_user_data(tm));
                if (!self || (self->voice_mode_ != 1 && self->voice_mode_ != 2)) return;
                ++self->voice_anim_tick_;
                static constexpr int kH[8] = {10, 18, 26, 20, 14, 24, 16, 12};
                for (int i = 0; i < 5; ++i) {
                    if (self->voice_bars_[i]) {
                        const int h = (self->voice_mode_ == 1)
                                    ? kH[(self->voice_anim_tick_ + i * 2) & 7]
                                    : (12 + ((self->voice_anim_tick_ + i) & 3) * 3);
                        lv_obj_set_height(self->voice_bars_[i], h);
                    }
                }
                if (self->voice_ring_) {
                    lv_obj_set_style_border_opa(self->voice_ring_,
                                                (self->voice_anim_tick_ & 2) ? LV_OPA_80 : LV_OPA_30, 0);
                }
            }, 95, this);
        } else {
            lv_timer_resume(voice_timer_);
        }
    } else {
        if (voice_timer_) lv_timer_pause(voice_timer_);
        static constexpr int kRest[5] = {10, 18, 24, 18, 10};
        for (int i = 0; i < 5; ++i) {
            if (voice_bars_[i]) lv_obj_set_height(voice_bars_[i], kRest[i]);
        }
        if (voice_ring_) lv_obj_set_style_border_opa(voice_ring_, LV_OPA_40, 0);
    }
}

void ScreenNetease::start_voice_search_hold()
{
    if (!is_network_available()) {
        set_voice_ui_state(3, "当前无网络，需联网搜歌");
        show_toast("当前无网络，搜歌需要联网");
        return;
    }
    if (voice_holding_) return;
    if (voice_reset_timer_) {
        lv_timer_delete(voice_reset_timer_);
        voice_reset_timer_ = nullptr;
    }
    voice_holding_ = true;
    voice_anim_tick_ = 0;
    set_voice_ui_state(1, "正在收音，松开搜歌");
    const bool started = ai_agents_start_voice_music_search(
        [this](const std::string &status, bool finished) {
            if (!is_active_.load(std::memory_order_acquire)) return;
            if (finished) {
                voice_holding_ = false;
                set_voice_ui_state(3, status.empty() ? "语音搜歌失败" : status.c_str());
                if (voice_reset_timer_) lv_timer_delete(voice_reset_timer_);
                voice_reset_timer_ = lv_timer_create([](lv_timer_t *tm) {
                    auto *self = static_cast<ScreenNetease *>(lv_timer_get_user_data(tm));
                    if (!self) return;
                    self->voice_reset_timer_ = nullptr;
                    if (self->voice_mode_ == 3) self->set_voice_ui_state(0);
                }, 2200, this);
                lv_timer_set_repeat_count(voice_reset_timer_, 1);
            } else {
                set_voice_ui_state(2, status.empty() ? "正在识别歌名..." : status.c_str());
            }
        },
        [this](const std::string &query) {
            if (!is_active_.load(std::memory_order_acquire)) return;
            voice_holding_ = false;
            reset_voice_ui(false);
            if (!query.empty()) {
                search_return_view_ = View::Menu;
                start_online_search(query);
            }
        });
    if (!started) voice_holding_ = false;
}

void ScreenNetease::release_voice_search_hold()
{
    if (!voice_holding_) return;
    voice_holding_ = false;
    if (voice_mode_ != 2) set_voice_ui_state(2, "正在识别歌名...");
    ai_agents_release_voice_music_search();
}

void ScreenNetease::reset_voice_ui(bool cancel_agent)
{
    voice_holding_ = false;
    if (voice_reset_timer_) {
        lv_timer_delete(voice_reset_timer_);
        voice_reset_timer_ = nullptr;
    }
    set_voice_ui_state(0);
    if (cancel_agent) ai_agents_cancel_voice_music_search();
}

void ScreenNetease::show_bind_prompt_overlay()
{
    if (bind_prompt_overlay_ || !root_) return;
    bind_prompt_overlay_ = lv_obj_create(root_);
    lv_obj_remove_style_all(bind_prompt_overlay_);
    lv_obj_set_size(bind_prompt_overlay_, 360, 360);
    lv_obj_set_style_bg_color(bind_prompt_overlay_, col(kBg), 0);
    lv_obj_set_style_bg_opa(bind_prompt_overlay_, LV_OPA_80, 0);
    lv_obj_add_flag(bind_prompt_overlay_, LV_OBJ_FLAG_CLICKABLE);

    lv_obj_t *card = lv_obj_create(bind_prompt_overlay_);
    watch_ui::style_card(card, kSurface, 22, kBorder);
    lv_obj_set_size(card, 246, 176);
    lv_obj_center(card);

    lv_obj_t *ttl = lv_label_create(card);
    lv_obj_set_style_text_font(ttl, &font_ui_20, 0);
    lv_obj_set_style_text_color(ttl, col(kText), 0);
    lv_label_set_text(ttl, "需先绑定云端");
    lv_obj_align(ttl, LV_ALIGN_TOP_MID, 0, 16);

    lv_obj_t *msg = lv_label_create(card);
    lv_obj_set_style_text_font(msg, &font_ui_14, 0);
    lv_obj_set_style_text_color(msg, col(kSub), 0);
    lv_obj_set_width(msg, 214);
    lv_label_set_long_mode(msg, LV_LABEL_LONG_WRAP);
    lv_obj_set_style_text_align(msg, LV_TEXT_ALIGN_CENTER, 0);
    lv_label_set_text(msg, "使用在线网易云音乐需要先完成云端账号绑定");
    lv_obj_align(msg, LV_ALIGN_TOP_MID, 0, 50);

    lv_obj_t *ok = make_clean_btn(card, "去绑定", kNeRed, kNeRedPress, kText, &font_ui_14,
                                  98, 36, on_ui_btn, this, BtnAct::BindOpenCloud, nullptr, 18);
    lv_obj_set_pos(ok, 18, 122);
    lv_obj_t *off = make_clean_btn(card, "听离线", kSurfHi, kBorder, kText, &font_ui_14,
                                   98, 36, on_ui_btn, this, BtnAct::BindCloseOffline, nullptr, 18);
    lv_obj_set_pos(off, 130, 122);
}

void ScreenNetease::close_bind_prompt_overlay()
{
    if (bind_prompt_overlay_) {
        lv_obj_delete(bind_prompt_overlay_);
        bind_prompt_overlay_ = nullptr;
    }
}

void ScreenNetease::show_logout_modal(bool clear_cache)
{
    if (logout_modal_ || !root_) return;
    logout_modal_ = lv_obj_create(root_);
    lv_obj_remove_style_all(logout_modal_);
    lv_obj_set_size(logout_modal_, 360, 360);
    lv_obj_set_style_bg_color(logout_modal_, col(kBg), 0);
    lv_obj_set_style_bg_opa(logout_modal_, LV_OPA_80, 0);
    lv_obj_add_flag(logout_modal_, LV_OBJ_FLAG_CLICKABLE);

    lv_obj_t *card = lv_obj_create(logout_modal_);
    watch_ui::style_card(card, kSurface, 22, kBorder);
    lv_obj_set_size(card, 236, 162);
    lv_obj_center(card);

    lv_obj_t *ttl = lv_label_create(card);
    lv_obj_set_style_text_font(ttl, &font_ui_20, 0);
    lv_obj_set_style_text_color(ttl, col(kText), 0);
    lv_label_set_text(ttl, clear_cache ? "清空缓存？" : "退出网易云？");
    lv_obj_align(ttl, LV_ALIGN_TOP_MID, 0, 18);

    lv_obj_t *msg = lv_label_create(card);
    lv_obj_set_style_text_font(msg, &font_ui_14, 0);
    lv_obj_set_style_text_color(msg, col(kSub), 0);
    lv_obj_set_width(msg, 200);
    lv_obj_set_style_text_align(msg, LV_TEXT_ALIGN_CENTER, 0);
    lv_label_set_text(msg, clear_cache ? "清除播放缓存和最近播放，保留已下载歌曲"
                                     : "退出后仅保留已下载的本地歌曲");
    lv_obj_align(msg, LV_ALIGN_TOP_MID, 0, 54);

    lv_obj_t *cancel = make_clean_btn(card, "取消", kSurfHi, kBorder, kText, &font_ui_14,
                                      92, 36, on_ui_btn, this, BtnAct::CloseLogout, nullptr, 18);
    lv_obj_set_pos(cancel, 18, 108);
    lv_obj_t *ok = make_clean_btn(card, clear_cache ? "确认清理" : "确认退出", kNeRed, kNeRedPress, kText, &font_ui_14,
                                  92, 36, on_ui_btn, this, clear_cache ? BtnAct::DoClearCache : BtnAct::DoLogout, nullptr, 18);
    lv_obj_set_pos(ok, 126, 108);
}

void ScreenNetease::close_logout_modal()
{
    if (logout_modal_) {
        lv_obj_delete(logout_modal_);
        logout_modal_ = nullptr;
    }
}

void ScreenNetease::show_unlike_modal()
{
    if (unlike_modal_ || !root_) return;
    unlike_modal_ = lv_obj_create(root_);
    lv_obj_remove_style_all(unlike_modal_);
    lv_obj_set_size(unlike_modal_, 360, 360);
    lv_obj_set_style_bg_color(unlike_modal_, col(kBg), 0);
    lv_obj_set_style_bg_opa(unlike_modal_, LV_OPA_80, 0);
    lv_obj_add_flag(unlike_modal_, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_set_user_data(unlike_modal_, reinterpret_cast<void *>(static_cast<uintptr_t>(BtnAct::CancelUnlike)));
    lv_obj_add_event_cb(unlike_modal_, on_ui_btn, LV_EVENT_SHORT_CLICKED, this);

    lv_obj_t *card = lv_obj_create(unlike_modal_);
    watch_ui::style_card(card, kSurface, 22, kBorder);
    lv_obj_set_size(card, 240, 168);
    lv_obj_center(card);
    lv_obj_add_flag(card, LV_OBJ_FLAG_CLICKABLE);

    lv_obj_t *ttl = lv_label_create(card);
    lv_obj_set_style_text_font(ttl, &font_ui_20, 0);
    lv_obj_set_style_text_color(ttl, col(kText), 0);
    lv_label_set_text(ttl, "取消收藏");
    lv_obj_align(ttl, LV_ALIGN_TOP_MID, 0, 16);

    const std::string ct = watch_ui::sanitize_text(current_online_.title, &font_ui_14);
    std::string m = ct.empty() ? "确定将这首歌曲移出我喜欢的音乐?" : ("确定取消收藏\"" + ct + "\"?");
    lv_obj_t *msg = lv_label_create(card);
    lv_obj_set_style_text_font(msg, &font_ui_14, 0);
    lv_obj_set_style_text_color(msg, col(kSub), 0);
    lv_obj_set_width(msg, 206);
    lv_label_set_long_mode(msg, LV_LABEL_LONG_WRAP);
    lv_obj_set_style_text_align(msg, LV_TEXT_ALIGN_CENTER, 0);
    lv_label_set_text(msg, m.c_str());
    lv_obj_align(msg, LV_ALIGN_TOP_MID, 0, 50);

    lv_obj_t *cancel = make_clean_btn(card, "保留", kSurfHi, kBorder, kText, &font_ui_14,
                                      94, 36, on_ui_btn, this, BtnAct::CancelUnlike, nullptr, 18);
    lv_obj_set_pos(cancel, 18, 114);
    lv_obj_t *ok = make_clean_btn(card, "取消喜欢", kNeRed, kNeRedPress, kText, &font_ui_14,
                                  94, 36, on_ui_btn, this, BtnAct::ConfirmUnlike, nullptr, 18);
    lv_obj_set_pos(ok, 128, 114);
}

void ScreenNetease::close_unlike_modal()
{
    if (unlike_modal_) {
        lv_obj_delete(unlike_modal_);
        unlike_modal_ = nullptr;
    }
}

void ScreenNetease::show_song_actions(const OnlineSong &song)
{
    action_song_ = song;
    song_actions_ = lv_obj_create(root_);
    lv_obj_remove_style_all(song_actions_);
    lv_obj_set_size(song_actions_, 360, 360);
    lv_obj_set_style_bg_color(song_actions_, col(kBg), 0);
    lv_obj_set_style_bg_opa(song_actions_, LV_OPA_80, 0);
    lv_obj_add_flag(song_actions_, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_set_user_data(song_actions_, reinterpret_cast<void *>(static_cast<uintptr_t>(BtnAct::SongActionsClose)));
    lv_obj_add_event_cb(song_actions_, on_ui_btn, LV_EVENT_SHORT_CLICKED, this);

    auto *card = lv_obj_create(song_actions_);
    watch_ui::style_card(card, 0x302229, 22, 0x58343F);
    lv_obj_set_size(card, 242, 148);
    lv_obj_center(card);
    center_heading(card, watch_ui::sanitize_text(song.title, &font_ui_20).c_str(), 17);
    auto *next = make_clean_btn(card, "添加到下一首", kNeRed, kNeRedPress, kText, &font_ui_14,
                                132, 38, on_ui_btn, this, BtnAct::SongNext);
    lv_obj_set_pos(next, 11, 72);
    const bool downloaded = is_song_downloaded(song.title, song.artist);
    auto *download = make_clean_btn(card, downloaded ? "已下载" : "下载", kPlayingRow, kSurfHi,
                                    kText, &font_ui_14, 80, 38,
                                    downloaded ? nullptr : on_ui_btn, this, BtnAct::SongDownload);
    lv_obj_set_pos(download, 150, 72);
    if (downloaded) lv_obj_remove_flag(download, LV_OBJ_FLAG_CLICKABLE);
}

void ScreenNetease::close_song_actions()
{
    if (!song_actions_) return;
    lv_obj_delete(song_actions_);
    song_actions_ = nullptr;
    action_song_ = {};
}

namespace {
namespace ne_state = media::netease_offline;

ne_state::CloudBindingState cache_binding()
{
    const auto snap = watch_cloud::CloudClient::get_instance().snapshot();
    const auto cfg = watch_config::get();
    media::netease_offline::CloudBindingState st{};
    st.wifi_connected = AI_Agents::get_instance().is_wifi_connected();
    st.internet_offline = snap.internet_offline;
    st.cloud_connected = snap.connected;
    st.bound = snap.bound;
    st.binding_verified = snap.binding_verified;
    st.unbind_pending = snap.unbind_pending;
    st.binding_generation = snap.binding_generation;
    st.pending_unbind_generation = cfg.pending_unbind_generation;
    st.owner = snap.owner;
    return st;
}

// StorageIO serializes these files. Reject old jobs even when a later login
// uses the same NetEase uid, or a replacement card contains identical names.
enum SessionFile : unsigned { ProfileFile, QueueFile, PlayedFile, LikedFile, SessionFileCount };
constexpr const char *kSessionFiles[] = {"netease_profile.json", "netease_queue.json",
                                         "netease_played.json", "netease_liked.json"};
std::atomic<uint32_t> account_revision{0};
ne_state::CloudBindingState qr_binding; // Display thread only, alongside the active QR key.
std::atomic<uint32_t> cache_writes[SessionFileCount]{};

bool owns_document(const cJSON *doc, const ne_state::CachedProfileMeta &who)
{
    return who.uid > 0 && who.binding_generation >= 0 && !who.owner.empty() &&
           cJSON_GetNumberValue(cJSON_GetObjectItemCaseSensitive(doc, "uid")) == static_cast<double>(who.uid) &&
           cJSON_GetNumberValue(cJSON_GetObjectItemCaseSensitive(doc, "binding")) == who.binding_generation &&
           json_str(doc, "owner") == who.owner;
}

void tag_account(cJSON *doc, const ne_state::CachedProfileMeta &who)
{
    cJSON_AddNumberToObject(doc, "uid", static_cast<double>(who.uid));
    if (who.uid > 0) {
        cJSON_AddStringToObject(doc, "owner", who.owner.c_str());
        cJSON_AddNumberToObject(doc, "binding", who.binding_generation);
    }
}

struct SessionCacheTask {
    const uint32_t card = storage::sd_generation();
    const uint32_t revision = account_revision.load();

    bool current() const { return card == storage::sd_generation() && revision == account_revision.load(); }
};

bool save_session_file(SessionFile file, ne_state::CachedProfileMeta who, std::string json)
{
    if (!storage::sd_ready()) return false;
    if ((file != QueueFile || who.uid != 0) && !ne_state::should_accept_cached_profile(cache_binding(), who)) return false;
    const SessionCacheTask job;
    const auto seq = ++cache_writes[file];
    return Display::get_instance().send_storage_task([job, file, seq, who = std::move(who), json = std::move(json)] {
        if (file == QueueFile || file == PlayedFile) {
            for (int wait = 0; wait < 20 && Display::get_instance().is_interaction_busy(); ++wait) {
                if (seq != cache_writes[file].load()) return;
                vTaskDelay(pdMS_TO_TICKS(15));
            }
        }
        storage::SdAccess sd;
        if (!sd || job.card != storage::sd_generation() || seq != cache_writes[file].load()) return;
        if (file != QueueFile || who.uid != 0) {
            const auto now = cache_binding();
            if (!job.current() || !ne_state::should_accept_cached_profile(now, who)) return;
        }
        media::netease_cache::save_cached_file(kSessionFiles[file], json);
    });
}

void remove_session_files(ne_state::CachedProfileMeta who)
{
    if (who.uid <= 0 || who.owner.empty() || who.binding_generation < 0 || !storage::sd_ready()) return;
    const SessionCacheTask job;
    std::array<uint32_t, SessionFileCount> writes;
    for (unsigned i = 0; i < writes.size(); ++i) writes[i] = cache_writes[i].load();
    Display::get_instance().send_storage_task([job, writes, who = std::move(who)] {
        storage::SdAccess sd;
        if (!sd || !job.current()) return;
        for (unsigned i = 0; i < writes.size(); ++i) {
            std::string json;
            if (writes[i] != cache_writes[i].load() ||
                !media::netease_cache::load_cached_file(kSessionFiles[i], json)) continue;
            cJSON *doc = cJSON_ParseWithOpts(json.c_str(), nullptr, true);
            const bool owned = doc && owns_document(doc, who);
            cJSON_Delete(doc);
            if (owned && job.current() && writes[i] == cache_writes[i].load()) {
                media::netease_cache::remove_cached_file(kSessionFiles[i]);
            }
        }
    });
}
} // namespace

media::netease_offline::CloudBindingState ScreenNetease::cloud_binding_state() const
{
    return cache_binding();
}

bool ScreenNetease::is_network_available() const
{
    return media::netease_offline::is_network_available(cloud_binding_state());
}

bool ScreenNetease::is_song_cached(int64_t song_id) const
{
    if (song_id <= 0) return false;
    return storage::sd_ready() && std::binary_search(cached_song_ids_.begin(), cached_song_ids_.end(), song_id);
}

void ScreenNetease::purge_cached_session(bool delete_files)
{
    const ne_state::CachedProfileMeta victim{ne_uid_, cached_profile_binding_, cached_profile_owner_};
    ++account_revision;
    logged_in_ = false;
    ne_uid_ = 0;
    nickname_.clear();
    vip_type_ = 0;
    liked_total_ = 0;
    liked_etag_.clear();
    liked_songs_.clear();
    liked_ids_.clear();
    liked_next_offset_ = 0;
    liked_view_start_ = 0;
    liked_has_more_ = false;
    daily_songs_.clear();
    user_playlists_.clear();
    charts_.clear();
    pl_tracks_.clear();
    recent_plays_.clear();
    active_songs_.clear();
    next_songs_.clear();
    playing_queued_song_ = false;
    pre_queue_online_ = false;
    pre_queue_song_ = {};
    active_idx_ = -1;
    using_liked_queue_ = true;
    using_playlist_queue_ = false;
    active_playlist_id_ = 0;
    active_playlist_name_.clear();
    active_playlist_total_ = 0;
    active_playlist_has_more_ = false;
    active_playlist_base_ = active_playlist_next_offset_ = 0;
    voice_liked_offset_ = 0;
    voice_liked_total_ = 0;
    current_liked_global_idx_ = -1;
    saved_queue_mode_.clear();
    saved_playlist_id_ = 0;
    saved_playlist_name_.clear();
    saved_playlist_total_ = 0;
    profile_cached_ = false;
    profile_from_cache_ = false;
    cached_profile_owner_.clear();
    cached_profile_binding_ = -2;
    if (!play_state_ && !player_resolving_) {
        if (active_is_online_) current_online_ = {};
        if (!current_local_.url.empty() && current_local_.url == last_offline_url_) current_local_ = {};
    }
    last_offline_url_.clear();
    if (delete_files) remove_session_files(victim);
}

bool ScreenNetease::reconcile_cached_session_with_cloud()
{
    if (ne_uid_ <= 0 && !profile_from_cache_) return false;
    const auto cloud = cloud_binding_state();
    media::netease_offline::CachedProfileMeta meta{};
    meta.uid = ne_uid_;
    meta.owner = cached_profile_owner_;
    meta.binding_generation = cached_profile_binding_;
    if (!media::netease_offline::should_purge_cached_session(cloud, meta)) {
        if (cloud.bound && profile_from_cache_ && cloud.owner == cached_profile_owner_ &&
            cloud.binding_generation == cached_profile_binding_) {
            profile_from_cache_ = false;
        }
        return false;
    }
    ESP_LOGW(TAG, "Purging cached NetEase session after cloud binding change");
    purge_cached_session(true);
    if (is_active_.load(std::memory_order_acquire)) {
        if (view_ == View::Player) update_player_ui();
        else if (view_ == View::Menu) rebuild_active_tab();
    }
    return true;
}

void ScreenNetease::refresh_cached_song_ids()
{
    if (!storage::sd_ready()) return;
    const uint32_t target_gen = media::netease_cache::cache_generation();
    const auto card = storage::sd_generation();
    const auto gen_ptr = req_gen_;
    const uint32_t gen = req_gen_->load(std::memory_order_acquire);
    if (!Display::get_instance().send_storage_task([this, gen_ptr, gen, target_gen, card]() {
            if (gen_ptr->load(std::memory_order_acquire) != gen) return;
            auto ids = media::netease_cache::list_cached_song_ids();
            Display::get_instance().send_display_task([this, gen_ptr, gen, target_gen, card, ids = std::move(ids)]() mutable {
                if (gen_ptr->load(std::memory_order_acquire) != gen || card != storage::sd_generation()) return;
                loaded_cache_generation_ = target_gen;
                const bool changed = cached_song_ids_ != ids;
                cached_song_ids_ = std::move(ids);
                if (changed && is_active_.load(std::memory_order_acquire) && view_ == View::Menu && !is_network_available()) {
                    rebuild_active_tab();
                }
            });
        })) {
        return;
    }
}

void ScreenNetease::load_local_caches()
{
    const uint32_t sd_gen = storage::sd_ready() ? storage::sd_generation() : 0;
    if (local_caches_loaded_ && (sd_gen == 0 || loaded_sd_generation_ == sd_gen)) return;
    local_caches_loaded_ = true;
    loaded_sd_generation_ = sd_gen;
    const auto gen_ptr = req_gen_;
    const uint32_t gen = req_gen_->load(std::memory_order_acquire);
    const auto cloud = cloud_binding_state();

    struct RestoredQueue {
        bool valid = false;
        int64_t uid = 0;
        bool active_is_online = true;
        int play_mode = 0;
        std::string queue_kind;
        int active_idx = -1;
        int queue_offset = 0;
        int queue_total = 0;
        int64_t playlist_id = 0;
        std::string playlist_name;
        int playlist_total = 0;
        OnlineSong current_online{};
        LocalSong current_local{};
        bool playing_queued = false;
        bool pre_queue_online = false;
        OnlineSong pre_queue_song{};
        std::vector<OnlineSong> next_songs;
        std::vector<OnlineSong> tracks;
    };

    const SessionCacheTask job;
    const bool queued = Display::get_instance().send_storage_task([this, gen_ptr, gen, cloud, job]() {
        if (gen_ptr->load(std::memory_order_acquire) != gen) return;
        std::string liked_json, recent_json, profile_json, played_json, queue_json;
        const uint32_t cache_gen = media::netease_cache::cache_generation();
        auto cached_ids_on_sd = media::netease_cache::list_cached_song_ids();
        media::netease_cache::load_cached_file("netease_profile.json", profile_json);
        std::string nick;
        std::string prof_owner;
        int32_t prof_binding = -2;
        int64_t uid = 0;
        int vip = 0;
        bool from_cache_unverified = false;
        if (cJSON *profile = cJSON_ParseWithOpts(profile_json.c_str(), nullptr, true)) {
            media::netease_offline::CachedProfileMeta meta{};
            meta.uid = json_i64(profile, "uid");
            meta.owner = json_str(profile, "owner");
            meta.binding_generation = static_cast<int32_t>(json_i64(profile, "binding", -2));
            if (owns_document(profile, meta) && ne_state::should_accept_cached_profile(cloud, meta)) {
                uid = meta.uid;
                prof_owner = std::move(meta.owner);
                prof_binding = meta.binding_generation;
                nick = json_str(profile, "nick");
                vip = static_cast<int>(json_i64(profile, "vip"));
                from_cache_unverified = !cloud.bound;
            }
            cJSON_Delete(profile);
        }

        const ne_state::CachedProfileMeta who{uid, prof_binding, prof_owner};
        RestoredQueue rq{};
        if (media::netease_cache::load_cached_file("netease_queue.json", queue_json)) {
            if (cJSON *qdoc = cJSON_ParseWithOpts(queue_json.c_str(), nullptr, true)) {
                const int64_t q_uid = json_i64(qdoc, "uid", 0);
                const bool q_online = json_bool(qdoc, "active_is_online", true);
                const bool uid_ok = owns_document(qdoc, who) || (q_uid == 0 && !q_online);
                if (uid_ok) {
                    rq.uid = q_uid;
                    rq.active_is_online = q_online;
                    rq.play_mode = std::clamp<int>(static_cast<int>(json_i64(qdoc, "play_mode", 0)), 0, 2);
                    rq.queue_kind = json_str(qdoc, "queue_kind");
                    rq.active_idx = static_cast<int>(json_i64(qdoc, "active_idx", -1));
                    rq.queue_offset = std::max(0, static_cast<int>(json_i64(qdoc, "queue_offset", 0)));
                    rq.queue_total = std::max(0, static_cast<int>(json_i64(qdoc, "queue_total", 0)));
                    rq.playlist_id = json_i64(qdoc, "playlist_id", 0);
                    rq.playlist_name = json_str(qdoc, "playlist_name");
                    rq.playlist_total = std::max(0, static_cast<int>(json_i64(qdoc, "playlist_total", 0)));
                    rq.playing_queued = json_bool(qdoc, "playing_queued", false);
                    rq.pre_queue_online = json_bool(qdoc, "pre_queue_online", false);
                    parse_song_obj(cJSON_GetObjectItemCaseSensitive(qdoc, "current_online"), rq.current_online);
                    parse_song_obj(cJSON_GetObjectItemCaseSensitive(qdoc, "pre_queue_song"), rq.pre_queue_song);
                    if (const cJSON *loc = cJSON_GetObjectItemCaseSensitive(qdoc, "current_local"); cJSON_IsObject(loc)) {
                        rq.current_local.track_id = json_str(loc, "track_id");
                        rq.current_local.title = json_str(loc, "title");
                        rq.current_local.artist = json_str(loc, "artist");
                        rq.current_local.url = json_str(loc, "url");
                    }
                    const auto *next_account = q_uid > 0 ? qdoc : cJSON_GetObjectItemCaseSensitive(qdoc, "next_account");
                    if (next_account && owns_document(next_account, who)) {
                        parse_song_array(cJSON_GetObjectItemCaseSensitive(qdoc, "next_songs"), {}, rq.next_songs);
                    }
                    parse_song_array(cJSON_GetObjectItemCaseSensitive(qdoc, "tracks"), {}, rq.tracks);
                    rq.valid = (rq.active_is_online && (rq.current_online.id > 0 || !rq.tracks.empty())) ||
                               (!rq.active_is_online && !rq.current_local.url.empty());
                }
                cJSON_Delete(qdoc);
            }
        }

        std::vector<OnlineSong> played;
        std::string last_offline;
        std::string queue_mode;
        int64_t saved_pl_id = 0;
        std::string saved_pl_name;
        int saved_pl_total = 0;
        if (uid > 0 && media::netease_cache::load_cached_file("netease_played.json", played_json)) {
            if (cJSON *doc = cJSON_ParseWithOpts(played_json.c_str(), nullptr, true)) {
                if (owns_document(doc, who)) {
                    parse_song_array(cJSON_GetObjectItem(doc, "tracks"), {}, played);
                    last_offline = json_str(doc, "last_offline");
                    queue_mode = json_str(doc, "queue_mode");
                    saved_pl_id = json_i64(doc, "playlist_id", 0);
                    saved_pl_name = json_str(doc, "playlist_name");
                    saved_pl_total = static_cast<int>(json_i64(doc, "playlist_total", 0));
                }
                cJSON_Delete(doc);
            }
        }
        (void)media::netease_cache::load_cached_file("netease_liked.json", liked_json);
        (void)media::netease_cache::load_cached_file("netease_recent.json", recent_json);

        int total = 0;
        std::string cached_etag;
        std::vector<OnlineSong> cached_liked;
        std::vector<int64_t> cached_ids;
        if (!liked_json.empty()) {
            if (cJSON *root = cJSON_ParseWithOpts(liked_json.c_str(), nullptr, true)) {
                if (owns_document(root, who)) {
                    total = static_cast<int>(json_i64(root, "total", 0));
                    cached_etag = json_str(root, "etag");
                    parse_song_array(cJSON_GetObjectItemCaseSensitive(root, "tracks"), {}, cached_liked);
                    for (auto &s : cached_liked) {
                        s.liked = true;
                        cached_ids.push_back(s.id);
                    }
                }
                cJSON_Delete(root);
            }
        }

        std::vector<std::string> recents;
        if (!recent_json.empty()) {
            if (cJSON *arr = cJSON_ParseWithOpts(recent_json.c_str(), nullptr, true)) {
                if (cJSON_IsArray(arr)) {
                    const cJSON *it = nullptr;
                    cJSON_ArrayForEach(it, arr) {
                        if (cJSON_IsString(it) && it->valuestring && it->valuestring[0]) {
                            recents.emplace_back(it->valuestring);
                        }
                    }
                }
                cJSON_Delete(arr);
            }
        }

        Display::get_instance().send_display_task(
            [this, gen_ptr, gen, total, uid, vip, prof_binding, from_cache_unverified, cache_gen, job,
             saved_pl_id, saved_pl_total,
             prof_owner = std::move(prof_owner), nick = std::move(nick),
             played = std::move(played), last_offline = std::move(last_offline),
             queue_mode = std::move(queue_mode), saved_pl_name = std::move(saved_pl_name),
             cached_etag = std::move(cached_etag),
             cached_liked = std::move(cached_liked), cached_ids = std::move(cached_ids),
             cached_ids_on_sd = std::move(cached_ids_on_sd),
             recents = std::move(recents), rq = std::move(rq)]() mutable {
                if (gen_ptr->load(std::memory_order_acquire) != gen) return;
                loaded_cache_generation_ = cache_gen;
                cached_song_ids_ = std::move(cached_ids_on_sd);

                const auto now = cloud_binding_state();
                media::netease_offline::CachedProfileMeta meta{uid, prof_binding, prof_owner};
                const bool accept = job.current() && ne_state::should_accept_cached_profile(now, meta) &&
                                    (!status_received_ || ne_uid_ == uid);
                if (accept) {
                    logged_in_ = true;
                    ne_uid_ = uid;
                    nickname_ = std::move(nick);
                    vip_type_ = vip;
                    cached_profile_owner_ = std::move(prof_owner);
                    cached_profile_binding_ = prof_binding;
                    profile_from_cache_ = from_cache_unverified && !now.bound;
                    if (recent_plays_.empty()) recent_plays_ = std::move(played);
                    if (last_offline_url_.empty()) last_offline_url_ = std::move(last_offline);
                    if (saved_queue_mode_.empty() && !queue_mode.empty()) {
                        saved_queue_mode_ = std::move(queue_mode);
                        saved_playlist_id_ = saved_pl_id;
                        saved_playlist_name_ = std::move(saved_pl_name);
                        saved_playlist_total_ = saved_pl_total;
                    }
                }
                if (accept && liked_songs_.empty() && !cached_liked.empty()) {
                    liked_total_ = std::max(total, static_cast<int>(cached_liked.size()));
                    liked_etag_ = std::move(cached_etag);
                    liked_songs_ = std::move(cached_liked);
                    liked_next_offset_ = static_cast<int>(liked_songs_.size());
                    liked_has_more_ = liked_total_ > liked_next_offset_;
                    for (int64_t id : cached_ids) {
                        if (std::find(liked_ids_.begin(), liked_ids_.end(), id) == liked_ids_.end()) {
                            liked_ids_.push_back(id);
                        }
                    }
                }
                if (recent_searches_.empty() && !recents.empty()) {
                    recent_searches_ = std::move(recents);
                }

                if (job.card == storage::sd_generation() && rq.valid && current_online_.id == 0 && current_local_.url.empty() && !player_resolving_) {
                    const bool allow_queue = (rq.uid == 0 && !rq.active_is_online) ||
                                             (accept && rq.uid > 0 && logged_in_ && ne_uid_ == rq.uid);
                    if (allow_queue) {
                        play_mode_ = static_cast<PlayMode>(rq.play_mode);
                        if (play_mode_ == PlayMode::Shuffle && shuffle_seed_ == 0) shuffle_seed_ = esp_random();
                        if (accept && next_songs_.empty() && !rq.next_songs.empty()) next_songs_ = std::move(rq.next_songs);
                        if (rq.active_is_online) {
                            active_is_online_ = true;
                            current_online_ = rq.current_online.id > 0 ? std::move(rq.current_online) : rq.tracks.front();
                            local_duration_ms_ = current_online_.duration_ms;
                            playing_queued_song_ = rq.playing_queued && rq.pre_queue_song.id > 0;
                            pre_queue_online_ = rq.pre_queue_online;
                            pre_queue_song_ = std::move(rq.pre_queue_song);
                            active_songs_ = std::move(rq.tracks);
                            if (rq.queue_kind == "playlist" && rq.playlist_id > 0) {
                                using_liked_queue_ = false;
                                using_playlist_queue_ = true;
                                active_playlist_id_ = rq.playlist_id;
                                active_playlist_name_ = std::move(rq.playlist_name);
                                active_playlist_total_ = std::max(rq.playlist_total, static_cast<int>(active_songs_.size()));
                                active_playlist_base_ = std::min(rq.queue_offset, active_playlist_total_);
                                active_playlist_next_offset_ = active_playlist_base_ + static_cast<int>(active_songs_.size());
                                active_playlist_has_more_ = active_playlist_next_offset_ < active_playlist_total_;
                                voice_liked_offset_ = 0;
                                voice_liked_total_ = 0;
                            } else if (rq.queue_kind == "windowed_liked" && rq.queue_total > 0) {
                                using_liked_queue_ = false;
                                using_playlist_queue_ = false;
                                voice_liked_offset_ = rq.queue_offset;
                                voice_liked_total_ = std::max(rq.queue_total, rq.queue_offset + static_cast<int>(active_songs_.size()));
                            } else if (rq.queue_kind == "custom") {
                                using_liked_queue_ = false;
                                using_playlist_queue_ = false;
                                voice_liked_offset_ = 0;
                                voice_liked_total_ = 0;
                            } else {
                                using_liked_queue_ = true;
                                using_playlist_queue_ = false;
                                voice_liked_offset_ = 0;
                                voice_liked_total_ = 0;
                                if (active_songs_.empty() && !liked_songs_.empty()) active_songs_ = liked_songs_;
                            }
                            const int64_t lookup_id = playing_queued_song_ ? pre_queue_song_.id : current_online_.id;
                            const auto found = std::find_if(active_songs_.begin(), active_songs_.end(),
                                [lookup_id](const OnlineSong &s) { return s.id == lookup_id; });
                            active_idx_ = found == active_songs_.end() ? -1 : static_cast<int>(found - active_songs_.begin());
                            current_liked_global_idx_ = (voice_liked_total_ > 0 && active_idx_ >= 0)
                                ? (voice_liked_offset_ + active_idx_) : -1;
                        } else if (!rq.current_local.url.empty()) {
                            active_is_online_ = false;
                            current_local_ = std::move(rq.current_local);
                            last_offline_url_ = current_local_.url;
                        }
                    }
                }

                playback_history_loaded_ = true;
                if (storage::sd_ready() && !offline_scanned_ && !scan_offline_songs()) {
                    offline_scanned_ = true;
                }
                restore_player_selection();
                sync_liked_queue();
                if (is_active_.load(std::memory_order_acquire)) {
                    if (view_ == View::Player) {
                        update_player_ui();
                    } else if (view_ == View::Menu) {
                        if (tab_ == Tab::Queue && queue_focus_current_ && is_network_available()) {
                            if (using_playlist_queue_ && active_playlist_id_ > 0 && active_songs_.empty() &&
                                !pl_tracks_loading_) {
                                load_playlist_tracks(active_playlist_id_, active_playlist_name_, 0, false);
                            } else if (using_liked_queue_ && active_idx_ < 0 && current_online_.id > 0) {
                                liked_check_due_us_ = 0;
                                refresh_current_favorite();
                            }
                        }
                        rebuild_active_tab();
                    }
                }
                maybe_finish_pending_voice_resume();
            });
    });
    if (!queued) {
        local_caches_loaded_ = false;
        loaded_sd_generation_ = 0;
        playback_history_loaded_ = true;
    }
}

void ScreenNetease::restore_player_selection()
{
    if (logged_in_ && playback_history_loaded_ && current_online_.id == 0 &&
            current_local_.url.empty() && !player_resolving_) {
        if (!last_offline_url_.empty() && !offline_scanned_) return;
        const auto local = std::find_if(offline_songs_.begin(), offline_songs_.end(), [this](const LocalSong &song) {
            return song.url == last_offline_url_;
        });
        if (local != offline_songs_.end()) {
            active_is_online_ = false;
            active_idx_ = static_cast<int>(local - offline_songs_.begin());
            current_local_ = *local;
        } else {
            const auto &songs = recent_plays_.empty() ? liked_songs_ : recent_plays_;
            if (!songs.empty()) {
                active_is_online_ = true;
                current_online_ = songs.front();
                if (saved_queue_mode_ == "playlist" && saved_playlist_id_ > 0) {
                    using_liked_queue_ = false;
                    using_playlist_queue_ = true;
                    active_playlist_id_ = saved_playlist_id_;
                    active_playlist_name_ = saved_playlist_name_;
                    active_playlist_total_ = saved_playlist_total_;
                    active_playlist_base_ = active_playlist_next_offset_ = 0;
                    active_playlist_has_more_ = true;
                } else {
                    using_liked_queue_ = true;
                    using_playlist_queue_ = false;
                    sync_liked_queue();
                }
                local_duration_ms_ = current_online_.duration_ms;
            }
        }
    }
    if (is_active_.load(std::memory_order_acquire)) {
        if (view_ == View::Player) update_player_ui();
        else if (view_ == View::Menu && tab_ == Tab::Queue) rebuild_active_tab();
    }
}

void ScreenNetease::sync_liked_queue()
{
    if (!using_liked_queue_ || !active_is_online_ || (playing_queued_song_ && !pre_queue_online_)) return;
    if (!liked_songs_.empty() && (active_songs_.empty() || liked_songs_.size() >= active_songs_.size() || status_received_)) {
        active_songs_ = liked_songs_;
    }
    const auto current = std::find_if(active_songs_.begin(), active_songs_.end(), [this](const OnlineSong &song) {
        return song.id == (playing_queued_song_ ? pre_queue_song_.id : current_online_.id);
    });
    active_idx_ = current == active_songs_.end() ? -1 : static_cast<int>(current - active_songs_.begin());
}

void ScreenNetease::refresh_cache_stats()
{
    const auto count = media::netease_cache::stats().audio_bytes;
    Display::get_instance().send_display_task([this, count]() {
        if (cache_bytes_ == count) return;
        cache_bytes_ = count;
        if (tab_ == Tab::Account) rebuild_active_tab();
    });
}

void ScreenNetease::refresh_account_if_idle()
{
    reconcile_cached_session_with_cloud();
    if (!is_active_.load() || !playback_history_loaded_ ||
        (!last_offline_url_.empty() && !offline_scanned_ && current_local_.url.empty()) ||
        Display::get_instance().is_interaction_busy() ||
        !is_network_available() ||
        !ne_state::binding_active(cloud_binding_state())) return;
    if (esp_timer_get_time() - last_status_attempt_us_ < 30000000 && last_status_attempt_us_ != 0) return;
    const auto snap = media::MusicSession::get_instance().snapshot(false);
    if (player_resolving_ || snap.buffering || (snap.state == media::PlayStatus::Playing &&
            snap.play_url.starts_with("http") && snap.buffer_bytes < 65536)) return;
    fetch_status_and_liked(false);
}

void ScreenNetease::save_playback_queue()
{
    if (!storage::sd_ready()) return;
    const bool has_online = active_is_online_ && (current_online_.id > 0 || !active_songs_.empty());
    const bool has_local = !active_is_online_ && !current_local_.url.empty();
    if (!has_online && !has_local) return;
    if (has_online && ne_uid_ <= 0) return;

    const auto &src = (active_songs_.empty() && using_liked_queue_) ? liked_songs_ : active_songs_;
    const bool base_windowed = active_is_online_ && !using_liked_queue_ && !using_playlist_queue_ && voice_liked_total_ > 0;
    const int base_offset = base_windowed ? voice_liked_offset_ : 0;
    const int base_total = base_windowed ? voice_liked_total_
                         : (using_liked_queue_ ? std::max(liked_total_, static_cast<int>(src.size()))
                         : (using_playlist_queue_ ? std::max(active_playlist_total_, static_cast<int>(src.size()))
                         : static_cast<int>(src.size())));

    const ne_state::CachedProfileMeta who{active_is_online_ ? ne_uid_ : 0, cached_profile_binding_, cached_profile_owner_};
    auto build_json = [&](size_t max_tracks) -> std::string {
        cJSON *root = cJSON_CreateObject();
        if (!root) return {};
        cJSON_AddNumberToObject(root, "v", 1);
        tag_account(root, who);
        cJSON_AddBoolToObject(root, "active_is_online", active_is_online_);
        cJSON_AddNumberToObject(root, "play_mode", static_cast<int>(play_mode_));
        if (active_is_online_) {
            const auto win = media::netease_offline::compute_queue_save_window(
                static_cast<int>(src.size()), active_idx_, static_cast<int>(max_tracks), kLikedRows);
            const char *kind = "custom";
            int q_offset = 0;
            int q_total = base_total;
            if (using_playlist_queue_ && active_playlist_id_ > 0) {
                kind = "playlist";
                q_offset = active_playlist_base_ + win.start;
                cJSON_AddNumberToObject(root, "playlist_id", static_cast<double>(active_playlist_id_));
                cJSON_AddStringToObject(root, "playlist_name", active_playlist_name_.c_str());
                cJSON_AddNumberToObject(root, "playlist_total", base_total);
            } else if (base_windowed || (using_liked_queue_ && win.start > 0)) {
                kind = "windowed_liked";
                q_offset = base_offset + win.start;
                q_total = std::max(base_total, q_offset + win.count);
            } else if (using_liked_queue_) {
                kind = "liked";
            }
            cJSON_AddStringToObject(root, "queue_kind", kind);
            cJSON_AddNumberToObject(root, "active_idx", win.active_in_window);
            cJSON_AddNumberToObject(root, "queue_offset", q_offset);
            cJSON_AddNumberToObject(root, "queue_total", q_total);
            if (current_online_.id > 0) {
                if (cJSON *cur = serialize_song_obj(current_online_)) {
                    cJSON_AddItemToObject(root, "current_online", cur);
                }
            }
            cJSON_AddBoolToObject(root, "playing_queued", playing_queued_song_);
            cJSON_AddBoolToObject(root, "pre_queue_online", pre_queue_online_);
            if (playing_queued_song_ && pre_queue_song_.id > 0) {
                if (cJSON *pre = serialize_song_obj(pre_queue_song_)) {
                    cJSON_AddItemToObject(root, "pre_queue_song", pre);
                }
            }
            if (cJSON *tracks = cJSON_AddArrayToObject(root, "tracks")) {
                for (int i = win.start; i < win.start + win.count; ++i) {
                    if (cJSON *entry = serialize_song_obj(src[i])) {
                        cJSON_AddItemToArray(tracks, entry);
                    }
                }
            }
        } else {
            cJSON_AddStringToObject(root, "queue_kind", "offline");
            if (cJSON *loc = cJSON_CreateObject()) {
                cJSON_AddStringToObject(loc, "track_id", current_local_.track_id.c_str());
                cJSON_AddStringToObject(loc, "title", current_local_.title.c_str());
                cJSON_AddStringToObject(loc, "artist", current_local_.artist.c_str());
                cJSON_AddStringToObject(loc, "url", current_local_.url.c_str());
                cJSON_AddItemToObject(root, "current_local", loc);
            }
        }
        if (!next_songs_.empty() && ne_uid_ > 0) {
            // A local track is anonymous, but its queued online inserts are not.
            if (!active_is_online_) {
                if (auto *account = cJSON_AddObjectToObject(root, "next_account")) {
                    tag_account(account, {ne_uid_, cached_profile_binding_, cached_profile_owner_});
                }
            }
            if (cJSON *next_arr = cJSON_AddArrayToObject(root, "next_songs")) {
                for (const auto &ns : next_songs_) {
                    if (cJSON *entry = serialize_song_obj(ns)) {
                        cJSON_AddItemToArray(next_arr, entry);
                    }
                }
            }
        }
        char *printed = cJSON_PrintUnformatted(root);
        cJSON_Delete(root);
        if (!printed) return {};
        std::string json(printed);
        cJSON_free(printed);
        return json;
    };

    std::string json;
    for (size_t cap : {kMaxSavedQueueSongs, size_t{40}, size_t{20}, size_t{10}}) {
        json = build_json(cap);
        if (!json.empty() && json.size() <= kMaxQueueJsonBytes) break;
    }
    if (json.empty() || json.size() > kMaxQueueJsonBytes) return;

    save_session_file(QueueFile, who, std::move(json));
}

void ScreenNetease::save_recent_plays()
{
    const ne_state::CachedProfileMeta who{ne_uid_, cached_profile_binding_, cached_profile_owner_};
    cJSON *root = cJSON_CreateObject();
    if (!root) return;
    tag_account(root, who);
    cJSON_AddStringToObject(root, "last_offline", last_offline_url_.c_str());
    const bool is_pl = active_is_online_ && using_playlist_queue_ && active_playlist_id_ > 0;
    cJSON_AddStringToObject(root, "queue_mode", is_pl ? "playlist" : "liked");
    if (is_pl) {
        cJSON_AddNumberToObject(root, "playlist_id", static_cast<double>(active_playlist_id_));
        cJSON_AddStringToObject(root, "playlist_name", active_playlist_name_.c_str());
        cJSON_AddNumberToObject(root, "playlist_total", active_playlist_total_);
    }
    cJSON *tracks = cJSON_AddArrayToObject(root, "tracks");
    if (tracks) {
        for (const auto &song : recent_plays_) {
            auto *entry = cJSON_CreateObject();
            if (!entry) break;
            cJSON_AddNumberToObject(entry, "id", static_cast<double>(song.id));
            cJSON_AddStringToObject(entry, "title", song.title.c_str());
            cJSON_AddStringToObject(entry, "artist", song.artist.c_str());
            cJSON_AddStringToObject(entry, "album", song.album.c_str());
            cJSON_AddNumberToObject(entry, "duration_ms", song.duration_ms);
            cJSON_AddNumberToObject(entry, "fee", song.fee);
            cJSON_AddBoolToObject(entry, "liked", song.liked);
            cJSON_AddItemToArray(tracks, entry);
        }
    }
    char *printed = cJSON_PrintUnformatted(root);
    cJSON_Delete(root);
    if (!printed) return;
    std::string json(printed);
    cJSON_free(printed);
    save_session_file(PlayedFile, who, std::move(json));
}

void ScreenNetease::save_liked_cache_json(const std::string &etag, int total, const std::vector<OnlineSong> &songs)
{
    const ne_state::CachedProfileMeta who{ne_uid_, cached_profile_binding_, cached_profile_owner_};
    auto build = [&](size_t max_count) -> std::string {
        cJSON *root = cJSON_CreateObject();
        if (!root) return {};
        tag_account(root, who);
        cJSON_AddStringToObject(root, "etag", etag.c_str());
        cJSON_AddNumberToObject(root, "total", total);
        cJSON *arr = cJSON_CreateArray();
        const size_t limit = std::min(songs.size(), max_count);
        for (size_t i = 0; i < limit; ++i) {
            if (cJSON *o = serialize_song_obj(songs[i], true)) {
                cJSON_AddItemToArray(arr, o);
            }
        }
        cJSON_AddItemToObject(root, "tracks", arr);
        char *printed = cJSON_PrintUnformatted(root);
        cJSON_Delete(root);
        if (!printed) return {};
        std::string json(printed);
        cJSON_free(printed);
        return json;
    };
    std::string json;
    for (size_t cap : {kMaxSavedLikedSongs, size_t{35}, size_t{20}}) {
        json = build(cap);
        if (!json.empty() && json.size() <= kMaxLikedJsonBytes) break;
    }
    if (json.empty() || json.size() > kMaxLikedJsonBytes) return;
    save_session_file(LikedFile, who, std::move(json));
}

void ScreenNetease::add_recent_search(const std::string &q)
{
    if (q.empty()) return;
    auto it = std::find(recent_searches_.begin(), recent_searches_.end(), q);
    if (it != recent_searches_.end()) recent_searches_.erase(it);
    recent_searches_.insert(recent_searches_.begin(), q);
    if (recent_searches_.size() > 6) recent_searches_.resize(6);
    save_recent_cache_json(recent_searches_);
}

bool ScreenNetease::scan_offline_songs()
{
    const auto gen_ptr = req_gen_;
    const uint32_t gen = req_gen_->load(std::memory_order_acquire);
    const auto card = storage::sd_generation();
    return Display::get_instance().send_storage_task([this, gen_ptr, gen, card]() {
        if (gen_ptr->load(std::memory_order_acquire) != gen) return;
        auto &session = media::MusicSession::get_instance();
        auto tracks = session.scan_local_tracks(96);
        for (auto &t : session.scan_netease_local_tracks(64)) {
            if (std::none_of(tracks.begin(), tracks.end(), [&](const auto &known) { return known.url == t.url; })) {
                tracks.push_back(std::move(t));
            }
        }
        std::vector<LocalSong> list;
        list.reserve(tracks.size());
        for (auto &t : tracks) {
            LocalSong ls;
            ls.track_id = std::move(t.track_id);
            ls.title = std::move(t.title);
            ls.artist = std::move(t.artist);
            ls.url = std::move(t.url);
            list.push_back(std::move(ls));
        }
        Display::get_instance().send_display_task([this, gen_ptr, gen, card, list = std::move(list)]() mutable {
            if (gen_ptr->load(std::memory_order_acquire) != gen || card != storage::sd_generation()) return;
            if ((!active_is_online_ || (playing_queued_song_ && !pre_queue_online_)) && !current_local_.url.empty()) {
                const auto current = std::find_if(list.begin(), list.end(), [this](const LocalSong &song) {
                    return song.url == current_local_.url;
                });
                const int idx = static_cast<int>(current - list.begin());
                if (current == list.end() && active_idx_ >= 0 && storage::sd_ready()) list.push_back(current_local_);
                active_idx_ = idx < static_cast<int>(list.size()) ? idx : -1;
            }
            offline_songs_ = std::move(list);
            offline_scanned_ = true;
            restore_player_selection();
            maybe_finish_pending_voice_resume();
            if (!is_active_.load(std::memory_order_acquire)) return;
            if (view_ == View::Menu && (tab_ == Tab::Offline || tab_ == Tab::Queue)) rebuild_active_tab();
            else if (view_ == View::SearchResults) rebuild_search_results();
        });
    });
}

void ScreenNetease::scan_quality_upgrades()
{
    quality_loading_ = true;
    const auto card = storage::sd_generation();
    const auto gen_ptr = req_gen_;
    const uint32_t gen = gen_ptr->load();
    if (!Display::get_instance().send_storage_task([this, gen_ptr, gen, card]() {
            std::vector<std::string> downloads;
            for (const auto &track : media::MusicSession::get_instance().scan_netease_local_tracks(256)) {
                if (track.url.starts_with("file://sdcard/music/netease/")) downloads.push_back(track.url);
            }
            auto jobs = media::netease_cache::quality_upgrades(downloads);
            Display::get_instance().send_display_task([this, gen_ptr, gen, card, jobs = std::move(jobs)]() mutable {
                if (gen_ptr->load() != gen || card != storage::sd_generation()) return;
                for (auto &job : jobs) {
                    if (!job.title.empty()) continue;
                    for (const auto *songs : {&liked_songs_, &recent_plays_, &daily_songs_}) {
                        const auto match = std::find_if(songs->begin(), songs->end(),
                            [&](const OnlineSong &song) { return song.id == job.id; });
                        if (match != songs->end()) {
                            job.title = match->title;
                            break;
                        }
                    }
                    if (job.title.empty()) job.title = "歌曲 " + std::to_string(job.id);
                }
                quality_loading_ = false;
                quality_upgrades_ = std::move(jobs);
                quality_page_ = std::min(quality_page_, (std::max<size_t>(1, quality_upgrades_.size()) - 1) / 10);
                if (tab_ == Tab::CacheQuality) rebuild_active_tab();
            });
        })) {
        quality_loading_ = false;
        rebuild_active_tab();
    }
}

void ScreenNetease::start_quality_upgrade(int index)
{
    if (!storage::sd_ready()) {
        show_toast(storage::sd_unavailable_message());
        return;
    }
    if (view_ != View::Menu || tab_ != Tab::CacheQuality || quality_loading_ || quality_upgrades_.empty() ||
        index >= static_cast<int>(quality_upgrades_.size())) return;
    if (!is_network_available()) {
        player_note_ = "当前无网络，升级音质需要联网";
        show_toast("当前无网络，升级音质需要联网");
        rebuild_active_tab();
        return;
    }
    auto jobs = index < 0 ? quality_upgrades_ :
        std::vector<media::netease_cache::QualityUpgrade>{quality_upgrades_[index]};
    if (media::MusicDownloader::get_instance().upgrade_netease_quality(std::move(jobs))) {
        opened_upgrade_progress_ = true;
        set_tab(Tab::Downloads);
    } else {
        player_note_ = "暂时无法开始升级，请检查网络或下载任务";
        rebuild_active_tab();
    }
}

bool ScreenNetease::is_song_downloaded(const std::string &title, const std::string &artist) const
{
    if (!storage::sd_ready()) return false;
    for (const auto &ls : offline_songs_) {
        if (ls.url.starts_with("file://sdcard/music/netease/") &&
            ls.title == title && (artist.empty() || ls.artist.empty() || ls.artist == artist)) {
            return true;
        }
    }
    return false;
}

bool ScreenNetease::is_song_liked(int64_t song_id) const
{
    if (song_id <= 0) return false;
    if (current_online_.id == song_id && current_online_.liked) return true;
    return std::find(liked_ids_.begin(), liked_ids_.end(), song_id) != liked_ids_.end();
}

void ScreenNetease::set_song_liked_local(int64_t song_id, bool liked)
{
    if (song_id <= 0) return;
    auto it = std::find(liked_ids_.begin(), liked_ids_.end(), song_id);
    if (liked && it == liked_ids_.end()) {
        liked_ids_.push_back(song_id);
    } else if (!liked && it != liked_ids_.end()) {
        liked_ids_.erase(it);
    }
    auto upd = [&](std::vector<OnlineSong> &vec) {
        for (auto &s : vec) {
            if (s.id == song_id) s.liked = liked;
        }
    };
    upd(liked_songs_);
    upd(daily_songs_);
    upd(pl_tracks_);
    upd(search_songs_);
    upd(recent_plays_);
    upd(active_songs_);
    if (current_online_.id == song_id) {
        current_online_.liked = liked;
        const std::string lyr = (active_lyric_idx_ >= 0 && active_lyric_idx_ < static_cast<int>(lyrics_.size()))
                              ? lyrics_[active_lyric_idx_].text : "";
        media::MusicSession::get_instance().note_netease_meta(song_id, liked, lyr);
    }
    if (is_active_.load(std::memory_order_acquire)) {
        update_heart_icon(active_is_online_ && is_song_liked(current_online_.id));
    }
}

void ScreenNetease::perform_like_toggle(bool next_like)
{
    if (!active_is_online_ || current_online_.id <= 0 || like_pending_id_ > 0) return;
    const auto access = media::netease_offline::classify_online_feature(cloud_binding_state(), logged_in_);
    if (access == media::netease_offline::OnlineFeatureDecision::Offline) {
        player_note_ = "当前无网络，需联网后收藏";
        if (is_active_.load(std::memory_order_acquire)) {
            update_player_ui();
            show_toast("当前无网络，需联网后收藏");
        }
        return;
    }
    if (access == media::netease_offline::OnlineFeatureDecision::CloudConnecting) {
        player_note_ = "云端连接中，请稍候重试";
        if (is_active_.load(std::memory_order_acquire)) {
            update_player_ui();
            show_toast("云端连接中，请稍候重试");
        }
        return;
    }
    if (access != media::netease_offline::OnlineFeatureDecision::Allowed) {
        if (is_active_.load(std::memory_order_acquire)) show_bind_prompt_overlay();
        return;
    }
    const OnlineSong song = current_online_;
    const int64_t sid = song.id;
    const int64_t uid = ne_uid_;
    like_pending_id_ = sid;
    ++liked_check_generation_;

    const auto gen_ptr = req_gen_;
    const uint32_t gen = req_gen_->load(std::memory_order_acquire);
    const bool queued = Display::get_instance().post_backend_task([this, gen_ptr, gen, song, sid, uid, next_like]() {
        if (gen_ptr->load(std::memory_order_acquire) != gen) return;
        char extra[48], payload[48];
        snprintf(extra, sizeof(extra), "song_id=%lld&like=%d", static_cast<long long>(sid), next_like ? 1 : 0);
        snprintf(payload, sizeof(payload), "netease:like:%lld:%d", static_cast<long long>(sid), next_like ? 1 : 0);
        const std::string url = watch_cloud::build_signed_device_url("/api/device/netease/like", extra, payload);
        int code = 0;
        std::string body;
        bool ok = false;
        int new_cnt = -1;
        std::string err;
        if (!url.empty() && http_json_call(url, HTTP_METHOD_POST, code, body) && code == 200) {
            if (cJSON *root = cJSON_ParseWithOpts(body.c_str(), nullptr, true)) {
                ok = json_bool(root, "ok", false);
                new_cnt = static_cast<int>(json_i64(root, "liked_count", -1));
                cJSON_Delete(root);
            }
        } else {
            err = parse_detail_err(body, "收藏操作失败");
        }

        Display::get_instance().send_display_task([this, gen_ptr, gen, song, sid, uid, next_like, ok, new_cnt, err]() {
            if (gen_ptr->load(std::memory_order_acquire) != gen) return;
            like_pending_id_ = 0;
            if (!logged_in_ || uid != ne_uid_) return;
            if (!ok) {
                player_note_ = err.empty() ? (next_like ? "收藏失败，请重试" : "取消收藏失败，请重试") : err;
            } else {
                if (new_cnt >= 0) liked_total_ = new_cnt;
                liked_etag_.clear();
                std::erase_if(liked_songs_, [sid](const OnlineSong &s) { return s.id == sid; });
                if (next_like) liked_songs_.insert(liked_songs_.begin(), song);
                set_song_liked_local(sid, next_like);
                liked_view_start_ = 0;
                sync_liked_queue();
                save_liked_cache_json(liked_etag_, liked_total_, liked_songs_);
                load_liked_page(0, false);
            }
            if (is_active_.load(std::memory_order_acquire)) {
                if (view_ == View::Player) update_player_ui();
                else if (view_ == View::Menu) rebuild_active_tab();
            }
        });
    });
    if (!queued) {
        like_pending_id_ = 0;
        player_note_ = "请稍后重试";
        update_player_ui();
    }
}

void ScreenNetease::toggle_like_current()
{
    if (!active_is_online_ || current_online_.id <= 0 || like_pending_id_ > 0) return;
    const auto access = media::netease_offline::classify_online_feature(cloud_binding_state(), logged_in_);
    if (access == media::netease_offline::OnlineFeatureDecision::Offline) {
        player_note_ = "当前无网络，需联网后收藏";
        update_player_ui();
        show_toast("当前无网络，需联网后收藏");
        return;
    }
    if (access == media::netease_offline::OnlineFeatureDecision::CloudConnecting) {
        player_note_ = "云端连接中，请稍候重试";
        update_player_ui();
        show_toast("云端连接中，请稍候重试");
        return;
    }
    if (access == media::netease_offline::OnlineFeatureDecision::NeedBind) {
        show_bind_prompt_overlay();
        return;
    }
    if (access == media::netease_offline::OnlineFeatureDecision::NeedLogin) {
        start_qr_login();
        return;
    }
    if (is_song_liked(current_online_.id)) {
        show_unlike_modal();
    } else {
        perform_like_toggle(true);
    }
}

bool ScreenNetease::like_current_from_mcp(std::string &title_out, bool &already_liked_out, std::string &error_out)
{
    already_liked_out = false;
    if (!active_is_online_ || current_online_.id <= 0) {
        error_out = "当前没有正在播放的网易云在线歌曲";
        return false;
    }
    title_out = current_online_.title;
    const auto access = media::netease_offline::classify_online_feature(cloud_binding_state(), logged_in_);
    if (access == media::netease_offline::OnlineFeatureDecision::Offline) {
        error_out = "当前无网络，需联网后才能收藏";
        return false;
    }
    if (access == media::netease_offline::OnlineFeatureDecision::CloudConnecting) {
        error_out = "云端连接中，请稍候重试";
        return false;
    }
    if (access == media::netease_offline::OnlineFeatureDecision::NeedBind) {
        error_out = "请先绑定 VoCat 云端账号后再收藏";
        return false;
    }
    if (access == media::netease_offline::OnlineFeatureDecision::NeedLogin) {
        error_out = "请先登录网易云账号后再收藏";
        return false;
    }
    if (is_song_liked(current_online_.id)) {
        already_liked_out = true;
        return true;
    }
    if (like_pending_id_ > 0) {
        error_out = "正在处理上一条收藏请求，请稍候";
        return false;
    }
    perform_like_toggle(true);
    return true;
}

void ScreenNetease::fetch_status_and_liked(bool force_liked)
{
    reconcile_cached_session_with_cloud();
    const auto cloud = cloud_binding_state();
    if (!media::netease_offline::is_network_available(cloud)) {
        if (force_liked) show_toast("当前无网络，无法刷新");
        return;
    }
    if (!ne_state::binding_active(cloud)) {
        if (cloud.binding_verified) logged_in_ = false;
        return;
    }
    if (status_loading_) return;
    status_loading_ = true;
    last_status_attempt_us_ = esp_timer_get_time();
    const auto revision = account_revision.load();

    const auto gen_ptr = req_gen_;
    const uint32_t gen = req_gen_->load(std::memory_order_acquire);
    const bool queued = Display::get_instance().post_backend_task([this, gen_ptr, gen, force_liked, binding = cloud, revision]() {
        if (gen_ptr->load(std::memory_order_acquire) != gen) return;
        const std::string url = watch_cloud::build_signed_device_url("/api/device/netease/status", "", "netease:status");
        int code = 0;
        std::string body;
        const bool ok_http = !url.empty() && http_json_call(url, HTTP_METHOD_GET, code, body);

        bool logged = false;
        int64_t uid = 0;
        std::string nick;
        int vip = 0;
        int liked_cnt = 0;
        std::string err;

        if (!ok_http || code == 0) {
            err = url.empty() ? "时钟或绑定尚未就绪" : "云端连接失败";
        } else if (code != 200) {
            err = parse_detail_err(body, "获取网易云状态失败");
        } else if (cJSON *root = cJSON_ParseWithOpts(body.c_str(), nullptr, true)) {
            const cJSON *acct = cJSON_GetObjectItemCaseSensitive(root, "account");
            const cJSON *flag = cJSON_GetObjectItemCaseSensitive(acct, "logged_in");
            // A malformed success response is not an authoritative logout.
            if (!cJSON_IsBool(flag) && !(cJSON_IsNumber(flag) &&
                    (flag->valuedouble == 0 || flag->valuedouble == 1))) err = "云端返回解析失败";
            logged = json_bool(acct, "logged_in", false);
            uid = logged ? json_i64(acct, "uid", 0) : 0;
            nick = json_str(acct, "nickname");
            vip = static_cast<int>(json_i64(acct, "vip_type", 0));
            liked_cnt = static_cast<int>(json_i64(acct, "liked_count", 0));
            cJSON_Delete(root);
        } else {
            err = "云端返回解析失败";
        }

        Display::get_instance().send_display_task(
            [this, gen_ptr, gen, force_liked, logged, uid, nick = std::move(nick), vip, liked_cnt,
             err = std::move(err), binding, revision]() {
                if (gen_ptr->load(std::memory_order_acquire) != gen) return;
                status_loading_ = false;
                const auto now = cloud_binding_state();
                if (revision != account_revision.load() || !ne_state::same_active_binding(binding, now) ||
                    !err.empty() || (logged && uid <= 0)) return;
                status_received_ = true;
                const bool switched = ne_uid_ != uid || (logged && (cached_profile_owner_ != now.owner ||
                                      cached_profile_binding_ != now.binding_generation));
                const bool changed = logged_in_ != logged || switched || nickname_ != nick || vip_type_ != vip;
                if (switched || !logged) {
                    if (ne_uid_ > 0) {
                        ++account_revision;
                        remove_session_files({ne_uid_, cached_profile_binding_, cached_profile_owner_});
                    }
                    liked_ids_.clear();
                    liked_songs_.clear();
                    liked_etag_.clear();
                    recent_plays_.clear();
                    last_offline_url_.clear();
                    daily_songs_.clear();
                    user_playlists_.clear();
                    charts_.clear();
                    pl_tracks_.clear();
                    active_songs_.clear();
                    next_songs_.clear();
                    playing_queued_song_ = false;
                    active_idx_ = -1;
                    if (!logged && !play_state_ && !player_resolving_) {
                        current_online_ = {};
                    }
                }
                logged_in_ = logged;
                ne_uid_ = uid;
                nickname_ = nick;
                vip_type_ = vip;
                liked_total_ = liked_cnt;
                profile_from_cache_ = false;
                cached_profile_owner_ = logged ? now.owner : std::string{};
                cached_profile_binding_ = logged ? now.binding_generation : -2;
                if (logged && (changed || !profile_cached_)) {
                    if (cJSON *profile = cJSON_CreateObject()) {
                        cJSON_AddStringToObject(profile, "owner", now.owner.c_str());
                        cJSON_AddNumberToObject(profile, "binding", now.binding_generation);
                        cJSON_AddNumberToObject(profile, "uid", static_cast<double>(uid));
                        cJSON_AddStringToObject(profile, "nick", nick.c_str());
                        cJSON_AddNumberToObject(profile, "vip", vip);
                        char *printed = cJSON_PrintUnformatted(profile);
                        cJSON_Delete(profile);
                        if (printed) {
                            std::string json(printed);
                            cJSON_free(printed);
                            profile_cached_ = save_session_file(ProfileFile, {uid, now.binding_generation, now.owner},
                                                                std::move(json));
                        }
                    }
                }
                if (logged && (force_liked || (view_ == View::Menu && tab_ == Tab::Playlist &&
                        pl_src_ == PlaylistSource::Liked) ||
                        (view_ == View::Player && (liked_songs_.empty() || liked_etag_.empty())))) {
                    load_liked_page(0, force_liked);
                }
                restore_player_selection();
                maybe_finish_pending_voice_resume();
                if (logged && is_active_.load(std::memory_order_acquire) && view_ == View::Menu && tab_ == Tab::Queue) {
                    if (using_playlist_queue_ && active_playlist_id_ > 0 && active_songs_.empty() && !pl_tracks_loading_) {
                        load_playlist_tracks(active_playlist_id_, active_playlist_name_, 0, false);
                    } else if (using_liked_queue_ && active_idx_ < 0 && current_online_.id > 0) {
                        liked_check_due_us_ = 0;
                        refresh_current_favorite();
                    }
                }
                if (logged && changed && view_ == View::Menu) set_tab(tab_);
                if (changed) rebuild_active_tab();
            });
    });
    if (!queued) status_loading_ = false;
}

void ScreenNetease::load_liked_page(int offset, bool refresh, bool browse_next, int64_t play_after)
{
    if (!logged_in_ || liked_loading_) return;
    if (!is_network_available()) {
        queue_auto_advance_ = false;
        if (browse_next || offset > 0 || refresh) show_toast("当前无网络，需联网加载更多");
        return;
    }
    liked_loading_ = true;
    last_error_.clear();
    rebuild_active_tab();

    const auto gen_ptr = req_gen_;
    const uint32_t gen = req_gen_->load(std::memory_order_acquire);
    const int safe_off = std::max(0, offset);
    const int ref_flag = refresh ? 1 : 0;
    const auto uid = ne_uid_;
    const auto revision = account_revision.load();
    const std::string cur_etag = liked_etag_;

    const bool queued = Display::get_instance().post_backend_task([this, gen_ptr, gen, uid, revision, safe_off, ref_flag, browse_next, play_after, cur_etag]() {
        if (gen_ptr->load(std::memory_order_acquire) != gen) return;
        std::string extra = "offset=" + std::to_string(safe_off) + "&limit=" + std::to_string(kLikedFetchCount) +
                            "&refresh=" + std::to_string(ref_flag);
        if (safe_off == 0 && !ref_flag && !cur_etag.empty()) extra += "&etag=" + url_encode(cur_etag);
        char payload[48];
        snprintf(payload, sizeof(payload), "netease:liked:%d:%d:%d", safe_off, kLikedFetchCount, ref_flag);
        const std::string url = watch_cloud::build_signed_device_url("/api/device/netease/liked", extra, payload);

        int code = 0;
        std::string body;
        const bool ok_http = !url.empty() && http_json_call(url, HTTP_METHOD_GET, code, body);

        std::vector<OnlineSong> page;
        std::string new_etag;
        int total = 0;
        bool has_more = false;
        bool unchanged = false;
        bool unauth = false;
        std::string err;

        if (!ok_http || code == 0) {
            err = "加载歌单超时，请重试";
        } else if (code == 401) {
            unauth = true;
            err = "未登录网易云";
        } else if (code != 200) {
            err = parse_detail_err(body, "读取歌单失败");
        } else if (cJSON *root = cJSON_ParseWithOpts(body.c_str(), nullptr, true)) {
            unchanged = json_bool(root, "unchanged", false);
            new_etag = json_str(root, "etag");
            total = static_cast<int>(json_i64(root, "total", 0));
            has_more = json_bool(root, "has_more", false);
            if (!unchanged) {
                parse_song_array(cJSON_GetObjectItemCaseSensitive(root, "tracks"), {}, page);
                for (auto &s : page) s.liked = true;
            }
            cJSON_Delete(root);
        } else {
            err = "歌单解析失败";
        }

        Display::get_instance().send_display_task(
            [this, gen_ptr, gen, uid, revision, safe_off, browse_next, play_after, unchanged, cur_etag, new_etag = std::move(new_etag),
             total, has_more, unauth, err = std::move(err), page = std::move(page)]() mutable {
                if (gen_ptr->load(std::memory_order_acquire) != gen) return;
                liked_loading_ = false;
                if (!logged_in_ || uid != ne_uid_ || revision != account_revision.load() ||
                    !ne_state::should_accept_cached_profile(cloud_binding_state(),
                        {uid, cached_profile_binding_, cached_profile_owner_})) return;
                if (err.empty() && safe_off > 0 && (cur_etag != liked_etag_ || new_etag != cur_etag)) {
                    load_liked_page(0, false);
                    return;
                }
                last_error_ = err;
                if (unauth) {
                    queue_auto_advance_ = false;
                    logged_in_ = false;
                    liked_songs_.clear();
                    liked_total_ = 0;
                    liked_has_more_ = false;
                } else if (err.empty()) {
                    liked_total_ = total;
                    if (unchanged) queue_auto_advance_ = false;
                    if (!unchanged) {
                        liked_etag_ = std::move(new_etag);
                        liked_next_offset_ = safe_off + (page.empty() ? kLikedFetchCount : static_cast<int>(page.size()));
                        liked_has_more_ = has_more;
                        const int old_size = static_cast<int>(liked_songs_.size());
                        if (safe_off == 0) {
                            liked_songs_ = std::move(page);
                            liked_ids_.clear();
                            liked_view_start_ = 0;
                        } else {
                            liked_songs_.insert(liked_songs_.end(),
                                                std::make_move_iterator(page.begin()),
                                                std::make_move_iterator(page.end()));
                        }
                        const int start = safe_off == 0 ? 0 : old_size;
                        for (int i = start; i < static_cast<int>(liked_songs_.size()); ++i) {
                            liked_ids_.push_back(liked_songs_[i].id);
                        }
                        if (safe_off == 0 || liked_songs_.size() <= kMaxSavedLikedSongs) {
                            save_liked_cache_json(liked_etag_, liked_total_, liked_songs_);
                        }
                        if (browse_next && liked_view_start_ + kLikedRows < static_cast<int>(liked_songs_.size())) {
                            liked_view_start_ += kLikedRows;
                        }
                        if (queue_auto_advance_) {
                            queue_auto_advance_ = false;
                            const int total_loaded = static_cast<int>(liked_songs_.size()) +
                                static_cast<int>(next_songs_.size()) + (playing_queued_song_ ? 1 : 0);
                            if (queue_view_start_ + kLikedRows < total_loaded) {
                                queue_view_start_ += kLikedRows;
                                queue_focus_current_ = false;
                            }
                        }
                        sync_liked_queue();
                        if (play_after > 0 && using_liked_queue_ && current_online_.id == play_after) {
                            if (old_size < static_cast<int>(liked_songs_.size())) play_online_from(ActiveList::Liked, old_size);
                            else if (liked_has_more_) load_liked_page(liked_next_offset_, false, false, play_after);
                        }
                    }
                }
                restore_player_selection();
                maybe_finish_pending_voice_resume();
                if (is_active_.load(std::memory_order_acquire) && view_ == View::Menu &&
                    (tab_ == Tab::Queue || (tab_ == Tab::Playlist && pl_src_ == PlaylistSource::Liked))) {
                    if (tab_ == Tab::Queue && queue_focus_current_ && using_liked_queue_ &&
                        active_idx_ < 0 && current_online_.id > 0 && err.empty() && !unauth) {
                        liked_check_due_us_ = 0;
                        refresh_current_favorite();
                    }
                    rebuild_active_tab();
                }
            });
    });
    if (!queued) {
        liked_loading_ = false;
        queue_auto_advance_ = false;
        last_error_ = "请稍后重试";
        rebuild_active_tab();
    }
}

void ScreenNetease::load_queue_liked_window(int target_offset, int focus_global_idx)
{
    if (!logged_in_ || queue_window_loading_ || voice_liked_loading_) return;
    if (!is_network_available()) {
        show_toast("当前无网络，需联网加载更多");
        return;
    }
    queue_window_loading_ = true;
    if (is_active_.load(std::memory_order_acquire) && view_ == View::Menu && tab_ == Tab::Queue) {
        rebuild_active_tab();
    }
    const auto gen_ptr = req_gen_;
    const uint32_t gen = req_gen_->load(std::memory_order_acquire);
    const int64_t uid = ne_uid_;
    const int safe_off = std::max(0, target_offset);
    const bool queued = Display::get_instance().post_backend_task(
        [this, gen_ptr, gen, uid, safe_off, focus_global_idx]() {
            if (gen_ptr->load(std::memory_order_acquire) != gen) return;
            std::string error;
            int total = 0;
            auto songs = query_catalog({}, error, safe_off, 0, nullptr, &total);
            Display::get_instance().send_display_task(
                [this, gen_ptr, gen, uid, safe_off, focus_global_idx, total,
                 error = std::move(error), songs = std::move(songs)]() mutable {
                    if (gen_ptr->load(std::memory_order_acquire) != gen) return;
                    queue_window_loading_ = false;
                    if (!logged_in_ || uid != ne_uid_) return;
                    if (error.empty() && !songs.empty()) {
                        active_songs_ = std::move(songs);
                        voice_liked_offset_ = safe_off;
                        voice_liked_total_ = std::max(total, safe_off + static_cast<int>(active_songs_.size()));
                        const int64_t cur_id = playing_queued_song_ ? pre_queue_song_.id : current_online_.id;
                        const auto it = std::find_if(active_songs_.begin(), active_songs_.end(),
                                                     [cur_id](const OnlineSong &s) { return s.id == cur_id; });
                        active_idx_ = it == active_songs_.end() ? -1 : static_cast<int>(it - active_songs_.begin());
                        if (active_idx_ >= 0) current_liked_global_idx_ = safe_off + active_idx_;
                        if (focus_global_idx >= safe_off) {
                            const int local_pos = std::clamp(focus_global_idx - safe_off, 0,
                                                             static_cast<int>(active_songs_.size()) - 1);
                            queue_view_start_ = (local_pos / kLikedRows) * kLikedRows;
                        } else {
                            queue_view_start_ = 0;
                        }
                        save_playback_queue();
                    }
                    if (is_active_.load(std::memory_order_acquire) && view_ == View::Menu && tab_ == Tab::Queue) {
                        rebuild_active_tab();
                    }
                });
        });
    if (!queued) queue_window_loading_ = false;
}

void ScreenNetease::maybe_finish_pending_voice_resume()
{
    if (!pending_voice_resume_) return;
    const auto session = media::MusicSession::get_instance().snapshot(false);
    if (session.source == media::MusicSource::Netease &&
        (session.state == media::PlayStatus::Playing || session.state == media::PlayStatus::Buffering)) {
        pending_voice_resume_ = false;
        return;
    }
    if ((active_is_online_ && current_online_.id > 0) ||
        (!active_is_online_ && !current_local_.url.empty() && active_idx_ >= 0 &&
         active_idx_ < static_cast<int>(offline_songs_.size())) ||
        (!active_is_online_ && !offline_songs_.empty() && playback_history_loaded_ && !logged_in_)) {
        pending_voice_resume_ = false;
        toggle_play_pause();
        return;
    }
    const bool bound = watch_cloud::CloudClient::get_instance().snapshot().bound;
    if (playback_history_loaded_ && !status_loading_ && !liked_loading_ &&
        (status_received_ || !bound) && (last_offline_url_.empty() || offline_scanned_)) {
        pending_voice_resume_ = false;
        toggle_play_pause();
    }
}

void ScreenNetease::fetch_daily_recommend(bool force)
{
    if (!logged_in_ || daily_loading_ || (!force && !daily_songs_.empty())) return;
    if (!is_network_available()) {
        if (daily_songs_.empty()) last_error_ = "当前无网络，每日推荐需要联网";
        if (force || !daily_songs_.empty()) show_toast("当前无网络，需要联网");
        if (is_active_.load(std::memory_order_acquire) && view_ == View::Menu) rebuild_active_tab();
        return;
    }
    daily_loading_ = true;
    last_error_.clear();
    if (is_active_.load(std::memory_order_acquire) && view_ == View::Menu) rebuild_active_tab();

    const auto gen_ptr = req_gen_;
    const uint32_t gen = req_gen_->load(std::memory_order_acquire);
    Display::get_instance().post_backend_task([this, gen_ptr, gen]() {
        if (gen_ptr->load(std::memory_order_acquire) != gen) return;
        const std::string url = watch_cloud::build_signed_device_url("/api/device/netease/daily", "", "netease:daily");
        int code = 0;
        std::string body;
        const bool ok_http = !url.empty() && http_json_call(url, HTTP_METHOD_GET, code, body);
        std::vector<OnlineSong> list;
        std::string err;
        if (!ok_http || code == 0) err = "获取每日推荐超时";
        else if (code == 401) err = "请先登录网易云";
        else if (code != 200) err = parse_detail_err(body, "获取每日推荐失败");
        else if (cJSON *root = cJSON_ParseWithOpts(body.c_str(), nullptr, true)) {
            parse_song_array(cJSON_GetObjectItemCaseSensitive(root, "tracks"), {}, list);
            cJSON_Delete(root);
        } else {
            err = "每日推荐解析失败";
        }
        Display::get_instance().send_display_task([this, gen_ptr, gen, err = std::move(err), list = std::move(list)]() mutable {
            if (gen_ptr->load(std::memory_order_acquire) != gen) return;
            daily_loading_ = false;
            last_error_ = err;
            if (err.empty()) daily_songs_ = std::move(list);
            if (is_active_.load(std::memory_order_acquire) && view_ == View::Menu && tab_ == Tab::Playlist) {
                rebuild_active_tab();
            }
        });
    });
}

void ScreenNetease::fetch_user_playlists(bool force)
{
    if (!logged_in_ || playlists_loading_ || (!force && !user_playlists_.empty())) return;
    if (!is_network_available()) {
        if (user_playlists_.empty()) last_error_ = "当前无网络，我的歌单需要联网";
        if (force || !user_playlists_.empty()) show_toast("当前无网络，需要联网");
        if (is_active_.load(std::memory_order_acquire) && view_ == View::Menu) rebuild_active_tab();
        return;
    }
    playlists_loading_ = true;
    last_error_.clear();
    if (is_active_.load(std::memory_order_acquire) && view_ == View::Menu) rebuild_active_tab();

    const auto gen_ptr = req_gen_;
    const uint32_t gen = req_gen_->load(std::memory_order_acquire);
    Display::get_instance().post_backend_task([this, gen_ptr, gen]() {
        if (gen_ptr->load(std::memory_order_acquire) != gen) return;
        const std::string url = watch_cloud::build_signed_device_url(
            "/api/device/netease/playlists", "limit=20", "netease:playlists");
        int code = 0;
        std::string body;
        const bool ok_http = !url.empty() && http_json_call(url, HTTP_METHOD_GET, code, body);
        std::vector<PlaylistSummary> pls;
        std::string err;
        if (!ok_http || code == 0) err = "获取歌单失败";
        else if (code != 200) err = parse_detail_err(body, "读取歌单失败");
        else if (cJSON *root = cJSON_ParseWithOpts(body.c_str(), nullptr, true)) {
            const cJSON *arr = cJSON_GetObjectItemCaseSensitive(root, "playlists");
            if (cJSON_IsArray(arr)) {
                const cJSON *it = nullptr;
                cJSON_ArrayForEach(it, arr) {
                    PlaylistSummary p;
                    p.id = json_i64(it, "id", 0);
                    p.name = json_str(it, "name");
                    p.track_count = static_cast<int>(json_i64(it, "track_count", 0));
                    p.mine = json_bool(it, "mine", false);
                    if (p.id > 0) pls.push_back(std::move(p));
                }
            }
            cJSON_Delete(root);
        } else {
            err = "歌单解析失败";
        }
        Display::get_instance().send_display_task([this, gen_ptr, gen, err = std::move(err), pls = std::move(pls)]() mutable {
            if (gen_ptr->load(std::memory_order_acquire) != gen) return;
            playlists_loading_ = false;
            last_error_ = err;
            if (err.empty()) user_playlists_ = std::move(pls);
            if (is_active_.load(std::memory_order_acquire) && view_ == View::Menu && tab_ == Tab::Playlist) {
                rebuild_active_tab();
            }
        });
    });
}

void ScreenNetease::fetch_charts()
{
    if (!logged_in_ || charts_loading_) return;
    if (!is_network_available()) {
        if (charts_.empty()) last_error_ = "当前无网络，排行榜需要联网";
        else show_toast("当前无网络，需要联网");
        if (is_active_.load(std::memory_order_acquire) && view_ == View::Menu) rebuild_active_tab();
        return;
    }
    charts_loading_ = true;
    last_error_.clear();
    const auto gen_ptr = req_gen_;
    const uint32_t gen = req_gen_->load(std::memory_order_acquire);
    const bool queued = Display::get_instance().post_backend_task([this, gen_ptr, gen]() {
        if (gen_ptr->load(std::memory_order_acquire) != gen) return;
        const auto url = watch_cloud::build_signed_device_url(
            "/api/device/netease/toplist", "", "netease:toplist");
        int code = 0;
        std::string body;
        std::vector<PlaylistSummary> charts;
        bool ok = !url.empty() && http_json_call(url, HTTP_METHOD_GET, code, body) && code == 200;
        if (ok) {
            auto *root = cJSON_Parse(body.c_str());
            const auto *arr = root ? cJSON_GetObjectItemCaseSensitive(root, "charts") : nullptr;
            ok = cJSON_IsArray(arr);
            if (ok) {
                const cJSON *entry = nullptr;
                cJSON_ArrayForEach(entry, arr) {
                    PlaylistSummary item;
                    item.id = json_i64(entry, "id");
                    item.name = json_str(entry, "name");
                    item.track_count = static_cast<int>(json_i64(entry, "track_count"));
                    if (item.id > 0 && !item.name.empty()) charts.push_back(std::move(item));
                }
            }
            cJSON_Delete(root);
        }
        Display::get_instance().send_display_task([this, gen_ptr, gen, ok, charts = std::move(charts)]() mutable {
            if (gen_ptr->load(std::memory_order_acquire) != gen) return;
            charts_loading_ = false;
            if (ok) charts_ = std::move(charts);
            else if (charts_.empty()) last_error_ = "读取排行榜失败";
            if (tab_ == Tab::Charts) rebuild_active_tab();
        });
    });
    if (!queued) charts_loading_ = false;
}

void ScreenNetease::load_playlist_tracks(int64_t pid, const std::string &name, int offset, bool refresh,
                                         PlaylistFetch use)
{
    const bool browse = use == PlaylistFetch::Browse;
    if (!logged_in_ || pid <= 0 || (browse && pl_tracks_loading_)) return;
    if (!is_network_available()) {
        queue_auto_advance_ = false;
        if (browse && selected_pl_id_ != pid) {
            selected_pl_id_ = pid;
            selected_pl_name_ = name;
            pl_tracks_.clear();
        }
        last_error_ = "当前无网络，需联网加载歌单";
        show_toast("当前无网络，需联网加载歌单");
        if (is_active_.load(std::memory_order_acquire) && view_ == View::Menu) rebuild_active_tab();
        return;
    }
    // Browsing a different playlist must not redirect or truncate the playing queue.
    if (browse) {
        if (selected_pl_id_ != pid) pl_tracks_.clear();
        selected_pl_id_ = pid;
        selected_pl_name_ = name;
        pl_tracks_loading_ = true;
    }
    const bool queue_only = use == PlaylistFetch::Queue || use == PlaylistFetch::QueuePrevious;
    const auto page_seq = browse ? 0u : (queue_only ? playlist_page_seq_ : ++playlist_page_seq_);
    // A restored window can start less than a full page from the beginning.
    const int previous_end = use == PlaylistFetch::Previous || use == PlaylistFetch::QueuePrevious
                           ? active_playlist_base_ : -1;
    last_error_.clear();
    if (is_active_.load(std::memory_order_acquire) && view_ == View::Menu) rebuild_active_tab();

    const auto gen_ptr = req_gen_;
    const uint32_t gen = req_gen_->load(std::memory_order_acquire);
    const int safe_off = std::max(0, offset);
    const int ref_flag = refresh ? 1 : 0;

    const auto uid = ne_uid_;
    const auto request = play_request_.load();
    auto &session = media::MusicSession::get_instance();
    const auto before = browse || queue_only ? media::MusicSnapshot{} : session.snapshot(false);
    const auto epoch = before.session_epoch;
    const bool was_paused = before.state == media::PlayStatus::Paused;
    const int queue_start = queue_view_start_;
    const auto stop_generation = session.playback_stop_generation();
    const bool queued = Display::get_instance().post_backend_task(
        [this, gen_ptr, gen, pid, safe_off, ref_flag, use, uid, request, epoch, stop_generation, page_seq,
         previous_end, queue_only, queue_start, was_paused]() {
        if (gen_ptr->load(std::memory_order_acquire) != gen) return;
        char extra[80], payload[48];
        snprintf(extra, sizeof(extra), "pid=%lld&offset=%d&limit=%d&refresh=%d",
                 static_cast<long long>(pid), safe_off, previous_end > 0 ? previous_end - safe_off : kLikedFetchCount, ref_flag);
        snprintf(payload, sizeof(payload), "netease:playlist:%lld", static_cast<long long>(pid));
        const std::string url = watch_cloud::build_signed_device_url(
            "/api/device/netease/playlist-tracks", extra, payload);
        int code = 0;
        std::string body;
        const bool ok_http = !url.empty() && http_json_call(url, HTTP_METHOD_GET, code, body);

        std::vector<OnlineSong> page;
        int total = 0;
        bool has_more = false;
        std::string err;
        if (!ok_http || code == 0) err = "读取歌单超时";
        else if (code != 200) err = parse_detail_err(body, "读取歌单曲目失败");
        else if (cJSON *root = cJSON_ParseWithOpts(body.c_str(), nullptr, true)) {
            total = static_cast<int>(json_i64(root, "total", 0));
            has_more = json_bool(root, "has_more", false);
            parse_song_array(cJSON_GetObjectItemCaseSensitive(root, "tracks"), {}, page);
            cJSON_Delete(root);
        } else {
            err = "歌单解析失败";
        }
        Display::get_instance().send_display_task(
            [this, gen_ptr, gen, pid, safe_off, total, has_more, use, uid, request, epoch, stop_generation, page_seq,
             previous_end, queue_only, queue_start, was_paused, err = std::move(err), page = std::move(page)]() mutable {
                if (gen_ptr->load(std::memory_order_acquire) != gen) return;
                if (use != PlaylistFetch::Browse) {
                    if (page_seq != playlist_page_seq_) return;
                    if (queue_only && (queue_start != queue_view_start_ || view_ != View::Menu || tab_ != Tab::Queue)) return;
                    if (!logged_in_ || uid != ne_uid_ || !using_playlist_queue_ || !active_is_online_ ||
                        active_playlist_id_ != pid || request != play_request_) return;
                    auto &music = media::MusicSession::get_instance();
                    const auto snap = music.snapshot(false);
                    const bool advance = !queue_only;
                    if (advance && (snap.session_epoch != epoch || snap.explicitly_stopped ||
                        (!was_paused && snap.state == media::PlayStatus::Paused) ||
                        stop_generation != music.playback_stop_generation() || play_mode_ == PlayMode::Shuffle ||
                        (use == PlaylistFetch::AutoNext && play_mode_ == PlayMode::SingleLoop))) return;
                    const bool wrap = safe_off == 0;
                    if (!err.empty() || page.empty()) {
                        last_error_ = err.empty() ? "歌单暂无歌曲" : err;
                        if (is_active_.load()) show_toast(last_error_.c_str());
                    } else if (previous_end >= 0) {
                        if (previous_end == active_playlist_base_) {
                            // Queue browsing must keep the playing song, even at the far end of the window.
                            if (previous_end == 0) { // previous at the very first song: loop to the last page
                                active_songs_.clear();
                                active_idx_ = -1;
                                active_playlist_has_more_ = has_more;
                                active_playlist_next_offset_ = safe_off + kLikedFetchCount;
                            } else if (advance && active_songs_.size() + page.size() > kMaxSavedQueueSongs) {
                                active_songs_.resize(kMaxSavedQueueSongs - kLikedFetchCount);
                                active_playlist_next_offset_ = previous_end + static_cast<int>(active_songs_.size());
                                active_playlist_has_more_ = true;
                            }
                            const int count = static_cast<int>(page.size());
                            active_songs_.insert(active_songs_.begin(), std::make_move_iterator(page.begin()),
                                                 std::make_move_iterator(page.end()));
                            if (active_idx_ >= 0) active_idx_ += count;
                            active_playlist_base_ = safe_off;
                            active_playlist_total_ = total;
                            queue_view_start_ = (count - 1) / kLikedRows * kLikedRows;
                            if (queue_only) {
                                queue_focus_current_ = false;
                                save_playback_queue();
                            }
                        }
                        // A concurrent queue page may already have prepended the requested songs.
                        if (advance && (active_idx_ > 0 || (previous_end == 0 && active_idx_ < 0))) step_track(-1);
                    } else if (wrap || safe_off == active_playlist_next_offset_) {
                        if (wrap) {
                            active_playlist_base_ = 0;
                            active_songs_.clear();
                            active_idx_ = -1;
                        }
                        // Keep automatic playback bounded even for very long server playlists.
                        if (advance && active_songs_.size() >= kMaxSavedQueueSongs) {
                            const int trim = static_cast<int>(active_songs_.size()) - static_cast<int>(kMaxSavedQueueSongs) + kLikedFetchCount;
                            active_songs_.erase(active_songs_.begin(), active_songs_.begin() + trim);
                            active_idx_ -= trim;
                            active_playlist_base_ += trim;
                            queue_view_start_ = std::max(0, queue_view_start_ - trim);
                        }
                        active_songs_.insert(active_songs_.end(), std::make_move_iterator(page.begin()),
                                             std::make_move_iterator(page.end()));
                        active_playlist_total_ = total;
                        active_playlist_has_more_ = has_more;
                        active_playlist_next_offset_ = safe_off + kLikedFetchCount;
                        if (!advance) {
                            queue_focus_current_ = false;
                            queue_view_start_ += kLikedRows;
                            save_playback_queue();
                        }
                    }
                    if (advance && previous_end < 0 && err.empty() && !page.empty() &&
                        active_idx_ + 1 < static_cast<int>(active_songs_.size())) {
                        // A concurrent UI page fetch may already have appended the same page.
                        step_track(1);
                        if (use == PlaylistFetch::AutoNext && play_request_ != request) {
                            auto_next_request_ = play_request_.load();
                        }
                    }
                    if (is_active_.load() && view_ == View::Menu && tab_ == Tab::Queue) rebuild_active_tab();
                    return;
                }
                pl_tracks_loading_ = false;
                if (!logged_in_ || uid != ne_uid_ || selected_pl_id_ != pid) return;
                last_error_ = err;
                if (err.empty()) {
                    pl_offset_ = safe_off;
                    pl_total_ = total;
                    pl_has_more_ = has_more;
                    if (safe_off == 0) pl_tracks_ = std::move(page);
                    else pl_tracks_.insert(pl_tracks_.end(),
                                           std::make_move_iterator(page.begin()),
                                           std::make_move_iterator(page.end()));
                    if (using_playlist_queue_ && active_playlist_id_ == pid &&
                        active_is_online_ && (!playing_queued_song_ || pre_queue_online_) &&
                        (active_songs_.empty() || safe_off + kLikedFetchCount >= active_playlist_next_offset_)) {
                        active_songs_ = pl_tracks_;
                        active_playlist_base_ = 0;
                        active_playlist_next_offset_ = safe_off + kLikedFetchCount;
                        active_playlist_total_ = total;
                        active_playlist_has_more_ = has_more;
                        const auto cur_it = std::find_if(active_songs_.begin(), active_songs_.end(),
                            [this](const OnlineSong &s) {
                                return s.id == (playing_queued_song_ ? pre_queue_song_.id : current_online_.id);
                            });
                        active_idx_ = cur_it == active_songs_.end() ? -1
                            : static_cast<int>(cur_it - active_songs_.begin());
                        save_playback_queue();
                        if (queue_focus_current_ && active_idx_ < 0 && has_more && active_songs_.size() < 200) {
                            load_playlist_tracks(pid, active_playlist_name_, active_playlist_next_offset_, false);
                        }
                    }
                } else {
                    queue_auto_advance_ = false;
                }
                if (is_active_.load(std::memory_order_acquire) && view_ == View::Menu &&
                    (tab_ == Tab::Playlist || tab_ == Tab::Queue)) {
                    rebuild_active_tab();
                }
            });
    });
    if (!queued) {
        if (browse) pl_tracks_loading_ = false;
        last_error_ = "请稍后重试";
        if (is_active_.load()) show_toast(last_error_.c_str());
    }
}

std::vector<ScreenNetease::OnlineSong> ScreenNetease::query_catalog(const std::string &query, std::string &error,
                                                                 int offset, int64_t anchor,
                                                                 int *page_offset, int *total)
{
    std::vector<OnlineSong> list;
    error.clear();
    if (page_offset) *page_offset = 0;
    if (total) *total = 0;
    const bool favorites = query.empty();
    const std::string suffix = std::to_string(kLikedFetchCount);
    std::string extra = favorites ? "offset=" + std::to_string(offset) + "&limit=" + suffix + "&refresh=0"
                                  : "q=" + url_encode(query) + "&offset=0&limit=15";
    std::string payload = favorites ? "netease:liked:" + std::to_string(offset) + ":" + suffix + ":0" : "netease:search";
    if (favorites && anchor > 0) {
        const auto id = std::to_string(anchor);
        extra += "&anchor_song_id=" + id;
        payload += ":anchor:" + id;
    }
    const std::string url = watch_cloud::build_signed_device_url(
        favorites ? "/api/device/netease/liked" : "/api/device/netease/search", extra, payload);
    int code = 0;
    std::string body;
    if (url.empty()) error = "请先绑定云端设备";
    else if (!http_json_call(url, HTTP_METHOD_GET, code, body) || code == 0) error = "网易云请求超时";
    else if (code == 401) error = "请先登录网易云";
    else if (code != 200) error = parse_detail_err(body, "网易云请求失败");
    else if (cJSON *root = cJSON_ParseWithOpts(body.c_str(), nullptr, true)) {
        parse_song_array(cJSON_GetObjectItemCaseSensitive(root, "tracks"), {}, list);
        if (page_offset) *page_offset = static_cast<int>(json_i64(root, "offset", 0));
        if (total) *total = static_cast<int>(json_i64(root, "total", 0));
        cJSON_Delete(root);
    } else error = "网易云结果解析失败";
    return list;
}

std::vector<int64_t> ScreenNetease::order_local_favorites(const std::vector<int64_t> &ids, bool *verified)
{
    std::vector<int64_t> result;
    if (verified) *verified = false;
    std::string csv;
    for (const auto id : ids) {
        if (!csv.empty()) csv += ',';
        csv += std::to_string(id);
    }
    if (csv.empty()) return result;
    const auto url = watch_cloud::build_signed_device_url(
        "/api/device/netease/liked", "local_ids=" + csv, "netease:liked:0:20:0:local:" + csv);
    int code = 0;
    std::string body;
    if (!url.empty() && http_json_call(url, HTTP_METHOD_GET, code, body) && code == 200) {
        if (auto *root = cJSON_ParseWithOpts(body.c_str(), nullptr, true)) {
            const auto *items = cJSON_GetObjectItemCaseSensitive(root, "ids");
            if (verified) *verified = cJSON_IsArray(items);
            const cJSON *item;
            cJSON_ArrayForEach(item, items) {
                if (cJSON_IsNumber(item) && item->valuedouble > 0 && item->valuedouble <= 9007199254740991.0) {
                    result.push_back(static_cast<int64_t>(item->valuedouble));
                }
            }
            cJSON_Delete(root);
        }
    }
    return result;
}

void ScreenNetease::show_voice_search(std::string query, std::vector<OnlineSong> songs)
{
    active_search_query_ = std::move(query);
    add_recent_search(active_search_query_);
    search_loading_ = false;
    last_error_.clear();
    search_songs_ = std::move(songs);
    set_view(View::SearchResults, 16);
}

void ScreenNetease::play_voice_online(OnlineSong song, std::vector<OnlineSong> queue, bool favorites,
                                      std::string local_url, int liked_offset, int liked_total)
{
    playing_queued_song_ = false;
    if (queue.empty()) queue.push_back(song);
    if (favorites) {
        pl_src_ = PlaylistSource::Liked;
        tab_ = Tab::Playlist;
    }
    active_songs_ = std::move(queue);
    using_liked_queue_ = false;
    using_playlist_queue_ = false;
    voice_liked_offset_ = liked_offset;
    voice_liked_total_ = favorites ? liked_total : 0;
    voice_liked_loading_ = false;
    const auto found = std::find_if(active_songs_.begin(), active_songs_.end(),
                                    [&](const OnlineSong &item) { return item.id == song.id; });
    active_idx_ = found == active_songs_.end() ? -1 : static_cast<int>(found - active_songs_.begin());
    current_liked_global_idx_ = (favorites && active_idx_ >= 0) ? (liked_offset + active_idx_) : -1;
    active_is_online_ = true;
    current_local_ = {};
    current_online_ = std::move(song);
    save_playback_queue();
    resolve_and_play(current_online_, false, std::move(local_url));
}

void ScreenNetease::play_voice_local(const media::TrackItem &item)
{
    offline_external_ = !item.url.starts_with("file://sdcard/music/netease/");
    tab_ = Tab::Offline;
    const auto found = std::find_if(offline_songs_.begin(), offline_songs_.end(),
                                    [&](const LocalSong &song) { return song.url == item.url; });
    if (found == offline_songs_.end()) {
        offline_songs_.push_back({item.track_id, item.title, item.artist, item.url});
        play_offline_index(static_cast<int>(offline_songs_.size()) - 1);
    } else play_offline_index(static_cast<int>(found - offline_songs_.begin()));
}

void ScreenNetease::resume_voice_player()
{
    const auto session = media::MusicSession::get_instance().snapshot(false);
    if (session.source == media::MusicSource::Netease &&
        (session.state == media::PlayStatus::Playing || session.state == media::PlayStatus::Buffering)) {
        pending_voice_resume_ = false;
        return;
    }
    const bool bound = watch_cloud::CloudClient::get_instance().snapshot().bound;
    if (!playback_history_loaded_ ||
        (!last_offline_url_.empty() && !offline_scanned_ && current_local_.url.empty()) ||
        (current_online_.id == 0 && current_local_.url.empty() &&
         (status_loading_ || liked_loading_ || (!status_received_ && bound)))) {
        pending_voice_resume_ = true;
        load_local_caches();
        if (bound && !status_received_ && !status_loading_) {
            fetch_status_and_liked(false);
        }
        return;
    }
    pending_voice_resume_ = false;
    toggle_play_pause();
}

void ScreenNetease::show_current_lyrics()
{
    lyrics_has_origin_ = false;
    set_view(View::Lyrics);
}

void ScreenNetease::start_online_search(const std::string &query)
{
    if (query.empty()) return;
    const auto access = media::netease_offline::classify_online_feature(cloud_binding_state(), logged_in_);
    if (access == media::netease_offline::OnlineFeatureDecision::Offline) {
        show_toast("当前无网络，搜歌需要联网");
        return;
    }
    if (access == media::netease_offline::OnlineFeatureDecision::CloudConnecting) {
        show_toast("云端连接中，请稍候重试");
        return;
    }
    if (access == media::netease_offline::OnlineFeatureDecision::NeedBind) {
        show_bind_prompt_overlay();
        return;
    }
    if (access == media::netease_offline::OnlineFeatureDecision::NeedLogin) {
        start_qr_login();
        return;
    }
    active_search_query_ = query;
    add_recent_search(query);
    search_loading_ = true;
    last_error_.clear();
    search_songs_.clear();
    set_view(View::SearchResults, 16);

    const auto gen_ptr = req_gen_;
    const uint32_t gen = req_gen_->load(std::memory_order_acquire);
    const std::string q = query;
    Display::get_instance().post_backend_task([this, gen_ptr, gen, q]() {
        if (gen_ptr->load(std::memory_order_acquire) != gen) return;
        std::string err;
        auto list = query_catalog(q, err);
        Display::get_instance().send_display_task(
            [this, gen_ptr, gen, q, err = std::move(err), list = std::move(list)]() mutable {
                if (gen_ptr->load(std::memory_order_acquire) != gen) return;
                search_loading_ = false;
                if (active_search_query_ != q) return;
                last_error_ = err;
                if (err.empty()) search_songs_ = std::move(list);
                if (is_active_.load(std::memory_order_acquire) && view_ == View::SearchResults) {
                    rebuild_search_results();
                }
            });
    });
}

void ScreenNetease::fetch_song_lyric(int64_t song_id)
{
    const bool local = !active_is_online_;
    const std::string file_url = local ? current_local_.url : current_play_url_;
    const bool downloaded = file_url.starts_with("file://sdcard/music/netease/");
    lyric_local_url_ = local ? file_url : std::string{};
    lyrics_.clear();
    lyric_target_y_ = -1;
    lyric_song_id_ = song_id;
    lyric_synced_ = false;
    lyric_instrumental_ = false;
    active_lyric_idx_ = -1;
    lyric_loading_ = song_id > 0 || downloaded;
    lyric_request_failed_ = false;
    if (is_active_.load(std::memory_order_acquire) && view_ == View::Lyrics) update_lyrics_ui(true);
    if (!lyric_loading_) return;

    const auto gen_ptr = req_gen_;
    const uint32_t gen = req_gen_->load(std::memory_order_acquire);
    const uint32_t selection = play_request_.load(std::memory_order_acquire);
    const bool queued = Display::get_instance().post_backend_task(
        [this, gen_ptr, gen, song_id, selection, local, downloaded, file_url]() {
        if (gen_ptr->load(std::memory_order_acquire) != gen) return;
        std::string body;
        int64_t id = song_id;
        const auto sd_generation = storage::sd_generation();
        if (downloaded) media::netease_cache::load_download_info(file_url, body);
        if (local && !body.empty()) {
            if (auto *info = cJSON_ParseWithOpts(body.c_str(), nullptr, true)) {
                id = json_i64(info, "song_id", 0);
                cJSON_Delete(info);
            }
        }
        bool failed = false;
        const bool cached_ok = !body.empty() && is_lyric_cache_complete(body, id);
        if (id > 0 && !cached_ok) {
            std::string cache_lrc;
            if (media::netease_cache::load_cached_lyric(id, cache_lrc) && is_lyric_cache_complete(cache_lrc, id)) {
                body = std::move(cache_lrc);
            } else if (AI_Agents::get_instance().is_wifi_connected() &&
                       !watch_cloud::CloudClient::get_instance().snapshot().internet_offline) {
                if (!body.empty()) {
                    ESP_LOGW("Netease", "Downloaded lyric metadata incomplete for song %lld, refreshing",
                             static_cast<long long>(id));
                }
                std::string fresh = request_lyric_json(id);
                if (!fresh.empty() && (body.empty() || is_lyric_cache_complete(fresh, id))) {
                    body = std::move(fresh);
                    if (downloaded && is_lyric_cache_complete(body, id)) {
                        media::netease_cache::refresh_download_lyrics(file_url, id, sd_generation, body);
                    }
                }
            } else if (body.empty() && !cache_lrc.empty()) {
                body = std::move(cache_lrc);
            }
            failed = body.empty();
        }
        Display::get_instance().send_display_task([this, gen_ptr, gen, song_id, id, selection, local, failed, body = std::move(body)]() {
            if (gen_ptr->load(std::memory_order_acquire) != gen ||
                play_request_.load(std::memory_order_acquire) != selection ||
                local == active_is_online_ || (local ? lyric_song_id_ != 0 : current_online_.id != song_id)) return;
            lyric_request_failed_ = failed;
            lyric_song_id_ = id;
            parse_and_set_lyrics(id, body);
        });
    });
    if (!queued) {
        lyric_request_failed_ = true;
        parse_and_set_lyrics(song_id, {});
    }
}

void ScreenNetease::parse_and_set_lyrics(int64_t song_id, const std::string &json_body)
{
    if (lyric_song_id_ != song_id || (active_is_online_ && current_online_.id != song_id)) return;
    lyric_loading_ = false;
    lyrics_.clear();
    lyric_synced_ = false;
    lyric_instrumental_ = false;
    active_lyric_idx_ = -1;

    if (!json_body.empty()) {
        if (cJSON *root = cJSON_ParseWithOpts(json_body.c_str(), nullptr, true)) {
            lyric_instrumental_ = json_bool(root, "instrumental", false);
            lyric_synced_ = json_bool(root, "synced", false);
            const cJSON *arr = cJSON_GetObjectItemCaseSensitive(root, "lines");
            if (cJSON_IsArray(arr)) {
                const cJSON *it = nullptr;
                cJSON_ArrayForEach(it, arr) {
                    LyricLine ln;
                    ln.time_ms = static_cast<uint32_t>(std::max<int64_t>(0, json_i64(it, "t", 0)));
                    const auto raw = json_str(it, "s");
                    const auto delimiter = raw.find_first_of(":");
                    const auto chinese_delimiter = raw.find("：");
                    auto prefix = raw.substr(0, std::min(delimiter, chinese_delimiter));
                    prefix.erase(prefix.find_last_not_of(" \t") + 1);
                    if (prefix == "作词" || prefix == "作曲" || prefix == "编曲" || prefix == "制作人" ||
                        prefix == "混音" || prefix == "母带" || prefix == "监制") continue;
                    ln.text = watch_ui::normalize_lyric_text(raw);
                    if (ln.text.find_first_not_of(" \t,.!?-") != std::string::npos) lyrics_.push_back(std::move(ln));
                }
            }
            cJSON_Delete(root);
        }
    }
    sync_active_lyric_line();
    update_lyric_tick_timer();
    if (is_active_.load(std::memory_order_acquire) && view_ == View::Lyrics) {
        update_lyrics_ui(true);
    } else if (is_active_.load(std::memory_order_acquire) && view_ == View::Player) {
        update_player_ui();
    }
}

void ScreenNetease::destroy_qr_widget()
{
    if (qr_code_) {
        lv_obj_delete(qr_code_);
        qr_code_ = nullptr;
    }
}

void ScreenNetease::stop_qr_timer()
{
    if (qr_poll_timer_) {
        lv_timer_delete(qr_poll_timer_);
        qr_poll_timer_ = nullptr;
    }
    qr_poll_in_flight_ = false;
}

void ScreenNetease::start_qr_login()
{
    const auto cloud = cloud_binding_state();
    if (!media::netease_offline::is_network_available(cloud)) {
        show_toast("当前无网络，请联网后登录");
        return;
    }
    if (!ne_state::binding_active(cloud)) {
        if (cloud.binding_verified) show_bind_prompt_overlay();
        else show_toast("云端连接中，请稍候重试");
        return;
    }
    stop_qr_timer();
    destroy_qr_widget();
    qr_unikey_.clear();
    qr_url_.clear();
    if (qr_status_lbl_) lv_label_set_text(qr_status_lbl_, "正在向云端申请二维码...");
    set_view(View::QrLogin);

    const auto gen_ptr = req_gen_;
    const uint32_t gen = req_gen_->load(std::memory_order_acquire);
    Display::get_instance().post_backend_task([this, gen_ptr, gen, cloud]() {
        if (gen_ptr->load(std::memory_order_acquire) != gen) return;
        const std::string url = watch_cloud::build_signed_device_url("/api/device/netease/qr/start", "", "netease:qr_start");
        int code = 0;
        std::string body;
        const bool ok_http = !url.empty() && http_json_call(url, HTTP_METHOD_POST, code, body);
        std::string key, qurl, err;
        if (!ok_http || code != 200) {
            err = ok_http ? parse_detail_err(body, "生成二维码失败") : "网络请求失败";
        } else if (cJSON *root = cJSON_ParseWithOpts(body.c_str(), nullptr, true)) {
            key = json_str(root, "unikey");
            qurl = json_str(root, "qr_url");
            cJSON_Delete(root);
            if (key.empty() || qurl.empty()) err = "二维码数据为空";
        } else {
            err = "二维码解析失败";
        }
        Display::get_instance().send_display_task(
            [this, gen_ptr, gen, cloud, key = std::move(key), qurl = std::move(qurl), err = std::move(err)]() {
                if (gen_ptr->load(std::memory_order_acquire) != gen ||
                    !is_active_.load(std::memory_order_acquire) || view_ != View::QrLogin ||
                    !ne_state::same_active_binding(cloud, cloud_binding_state())) return;
                if (!err.empty()) {
                    if (qr_status_lbl_) lv_label_set_text(qr_status_lbl_, err.c_str());
                    return;
                }
                qr_binding = cloud;
                qr_unikey_ = key;
                qr_url_ = qurl;
                destroy_qr_widget();
                if (qr_card_) {
                    qr_code_ = lv_qrcode_create(qr_card_);
                    lv_qrcode_set_size(qr_code_, 140);
                    lv_qrcode_set_quiet_zone(qr_code_, true);
                    if (lv_qrcode_update(qr_code_, qr_url_.data(), qr_url_.size()) == LV_RESULT_OK) {
                        lv_obj_center(qr_code_);
                        if (qr_status_lbl_) lv_label_set_text(qr_status_lbl_, "请使用网易云App扫码");
                    } else {
                        destroy_qr_widget();
                        if (qr_status_lbl_) lv_label_set_text(qr_status_lbl_, "二维码生成失败");
                        return;
                    }
                }
                qr_poll_timer_ = lv_timer_create([](lv_timer_t *tm) {
                    auto *self = static_cast<ScreenNetease *>(lv_timer_get_user_data(tm));
                    if (self) self->poll_qr_status();
                }, 2500, this);
            });
    });
}

void ScreenNetease::poll_qr_status()
{
    if (qr_poll_in_flight_ || qr_unikey_.empty() || view_ != View::QrLogin ||
        !is_active_.load(std::memory_order_acquire)) {
        return;
    }
    if (!ne_state::same_active_binding(qr_binding, cloud_binding_state())) {
        stop_qr_timer();
        destroy_qr_widget();
        set_view(View::Player);
        return;
    }
    qr_poll_in_flight_ = true;
    const auto gen_ptr = req_gen_;
    const uint32_t gen = req_gen_->load(std::memory_order_acquire);
    const std::string key = qr_unikey_;

    Display::get_instance().post_backend_task([this, gen_ptr, gen, key]() {
        if (gen_ptr->load(std::memory_order_acquire) != gen) return;
        const std::string url = watch_cloud::build_signed_device_url(
            "/api/device/netease/qr/check", "key=" + key, "netease:qr_check:" + key);
        int code = 0;
        std::string body;
        const bool ok_http = !url.empty() && http_json_call(url, HTTP_METHOD_GET, code, body);
        std::string st, msg, nick, err;
        int64_t uid = 0;
        int vip = 0;
        int liked_cnt = 0;
        if (!ok_http || code != 200) {
            err = ok_http ? parse_detail_err(body, "扫码校验失败") : "网络超时，继续等待...";
        } else if (cJSON *root = cJSON_ParseWithOpts(body.c_str(), nullptr, true)) {
            st = json_str(root, "status");
            msg = json_str(root, "message");
            if (st == "authorized") {
                const cJSON *acct = cJSON_GetObjectItemCaseSensitive(root, "account");
                uid = json_i64(acct, "uid", 0);
                nick = json_str(acct, "nickname");
                vip = static_cast<int>(json_i64(acct, "vip_type", 0));
                liked_cnt = static_cast<int>(json_i64(acct, "liked_count", 0));
            }
            cJSON_Delete(root);
        }
        Display::get_instance().send_display_task(
            [this, gen_ptr, gen, key, st = std::move(st), msg = std::move(msg),
             nick = std::move(nick), uid, vip, liked_cnt, err = std::move(err)]() {
                qr_poll_in_flight_ = false;
                if (gen_ptr->load(std::memory_order_acquire) != gen ||
                    !is_active_.load(std::memory_order_acquire) || view_ != View::QrLogin ||
                    key != qr_unikey_ || !ne_state::same_active_binding(qr_binding, cloud_binding_state())) return;
                if (!err.empty()) {
                    if (qr_status_lbl_) lv_label_set_text(qr_status_lbl_, err.c_str());
                    return;
                }
                if (st == "waiting") {
                    if (qr_status_lbl_) lv_label_set_text(qr_status_lbl_, "请使用网易云App扫码");
                } else if (st == "scanned") {
                    if (qr_status_lbl_) lv_label_set_text(qr_status_lbl_, "已扫码，请在手机点击确认");
                } else if (st == "expired") {
                    stop_qr_timer();
                    if (qr_status_lbl_) lv_label_set_text(qr_status_lbl_, "二维码已过期，请刷新");
                } else if (st == "authorized" && uid > 0) {
                    stop_qr_timer();
                    destroy_qr_widget();
                    ++account_revision;
                    cached_profile_owner_ = qr_binding.owner;
                    cached_profile_binding_ = qr_binding.binding_generation;
                    profile_cached_ = false;
                    logged_in_ = true;
                    ne_uid_ = uid;
                    nickname_ = nick;
                    vip_type_ = vip;
                    liked_total_ = liked_cnt;
                    liked_etag_.clear();
                    liked_songs_.clear();
                    pl_src_ = PlaylistSource::Liked;
                    set_view(View::Player);
                    last_status_attempt_us_ = 0;
                    load_liked_page(0, true);
                } else if (!msg.empty() && qr_status_lbl_) {
                    lv_label_set_text(qr_status_lbl_, msg.c_str());
                }
            });
    });
}

void ScreenNetease::perform_logout()
{
    if (!is_network_available()) {
        show_toast("当前无网络，需联网退出账号");
        return;
    }
    const auto binding = cloud_binding_state();
    if (!ne_state::binding_active(binding) || cached_profile_binding_ != binding.binding_generation ||
        cached_profile_owner_ != binding.owner || ne_uid_ <= 0) return;
    const auto revision = account_revision.load();
    const auto uid = ne_uid_;
    const auto gen_ptr = req_gen_;
    const uint32_t gen = req_gen_->load(std::memory_order_acquire);
    Display::get_instance().post_backend_task([this, gen_ptr, gen, binding, revision, uid]() {
        if (gen_ptr->load() != gen || revision != account_revision.load() ||
            !ne_state::same_active_binding(binding, cache_binding())) return;
        const std::string url = watch_cloud::build_signed_device_url("/api/device/netease/logout", "", "netease:logout");
        int code = 0;
        std::string body;
        const bool ok = !url.empty() && http_json_call(url, HTTP_METHOD_POST, code, body) && code == 200;
        Display::get_instance().send_display_task([this, gen_ptr, gen, ok, binding, revision, uid]() {
            if (gen_ptr->load(std::memory_order_acquire) != gen || revision != account_revision.load() ||
                uid != ne_uid_ || !ne_state::same_active_binding(binding, cloud_binding_state())) return;
            if (ok) {
                purge_cached_session(true);
                status_received_ = true;
                last_status_attempt_us_ = 0;
                set_tab(Tab::Offline);
            } else {
                last_error_ = "退出失败，请重试";
                if (is_active_.load(std::memory_order_acquire) && view_ == View::Menu) rebuild_active_tab();
            }
        });
    });
}

void ScreenNetease::play_offline_index(int idx)
{
    if (!watch_audio::can_start_music()) return;
    if (!storage::sd_ready()) {
        if (is_active_.load()) show_toast(storage::sd_unavailable_message());
        return;
    }
    if (idx < 0 || idx >= static_cast<int>(offline_songs_.size()) || !AudioPlaybackHelper::is_running()) return;
    ++play_request_;
    media::MusicSession::get_instance().note_user_action();
    media::MusicSession::get_instance().clear_proxy_fallback();
    if (BtSpeakerHelper::is_available()) {
        BtSpeakerHelper::call_function_async(BtSpeakerHelper::FunctionId::Pause);
    }

    active_is_online_ = false;
    playing_queued_song_ = false;
    pending_voice_resume_ = false;
    queue_anchoring_ = false;
    queue_window_loading_ = false;
    voice_liked_total_ = 0;
    current_liked_global_idx_ = -1;
    voice_liked_loading_ = false;
    active_idx_ = idx;
    current_local_ = offline_songs_[idx];
    last_offline_url_ = current_local_.url;
    current_online_ = OnlineSong{};
    save_playback_queue();
    current_play_url_ = current_local_.url;
    current_stream_direct_url_.clear();
    current_use_proxy_ = false;
    player_resolving_ = false;
    player_note_ = "已下载";
    interruption_epoch_ = 0;
    local_elapsed_ms_ = 0;
    local_duration_ms_ = 0;
    set_elapsed_anchor(0, false);
    update_lyric_tick_timer();
    buffering_ = false;
    expect_auto_next_ = true;
    if (refresh_timer_) lv_timer_resume(refresh_timer_);
    lyrics_.clear();
    lyric_target_y_ = -1;
    lyric_song_id_ = 0;
    active_lyric_idx_ = -1;
    fetch_song_lyric(0);

    media::TrackItem item{};
    item.track_id = "ne:" + current_local_.track_id;
    item.title = current_local_.title;
    item.artist = current_local_.artist;
    item.source_label = "网易云音乐";
    item.source = media::MusicSource::Netease;
    item.url = current_local_.url;
    item.local_url = current_local_.url;
    item.downloaded = true;
    media::MusicSession::get_instance().note_watch_track_selected(item, current_play_url_);
    media::MusicSession::get_instance().note_netease_meta(0, false, "");
    ai_agents_set_local_music_status(true, false, current_local_.title, current_play_url_);

    media::MusicDownloader::get_instance().set_stream_boost(false);
    AudioHelper::PlayUrlConfig cfg{};
    cfg.interrupt = true;
    AudioPlaybackHelper::call_function_async(
        AudioPlaybackHelper::FunctionId::Play, current_play_url_, BROOKESIA_DESCRIBE_TO_JSON(cfg).as_object());

    if (is_active_.load(std::memory_order_acquire)) {
        set_view(View::Player);
        update_player_ui();
    }
}

void ScreenNetease::play_online_from(ActiveList list_kind, int idx)
{
    if (!watch_audio::can_start_music()) return;
    if (!AudioPlaybackHelper::is_running()) return;
    const auto &vec = list_kind == ActiveList::Recent ? recent_plays_
                    : (list_kind == ActiveList::Daily) ? daily_songs_
                    : (list_kind == ActiveList::Playlist ? pl_tracks_
                    : (list_kind == ActiveList::Search ? search_songs_ : liked_songs_));
    if (idx < 0 || idx >= static_cast<int>(vec.size())) return;
    active_is_online_ = true;
    playing_queued_song_ = false;
    pending_voice_resume_ = false;
    queue_anchoring_ = false;
    queue_window_loading_ = false;
    voice_liked_total_ = 0;
    current_liked_global_idx_ = -1;
    voice_liked_loading_ = false;
    active_idx_ = idx;
    current_online_ = vec[idx];
    current_local_ = LocalSong{};
    using_liked_queue_ = list_kind == ActiveList::Recent || list_kind == ActiveList::Liked;
    using_playlist_queue_ = list_kind == ActiveList::Playlist && selected_pl_id_ > 0;
    if (using_playlist_queue_) {
        active_playlist_id_ = selected_pl_id_;
        active_playlist_name_ = selected_pl_name_;
        active_playlist_total_ = pl_total_;
        active_playlist_base_ = 0;
        active_playlist_next_offset_ = pl_offset_ + kLikedFetchCount;
        active_playlist_has_more_ = pl_has_more_;
    } else {
        active_playlist_id_ = 0;
        active_playlist_name_.clear();
        active_playlist_total_ = 0;
        active_playlist_has_more_ = false;
    }
    queue_focus_current_ = true;
    if (using_liked_queue_) sync_liked_queue();
    else active_songs_ = vec;
    save_playback_queue();
    resolve_and_play(current_online_);
}

void ScreenNetease::resolve_and_play(const OnlineSong &song, bool legacy_resolve, std::string local_url)
{
    if (!watch_audio::can_start_music()) return;
    if (!AudioPlaybackHelper::is_running() || song.id <= 0) return;
    ESP_LOGI(TAG, "Playback request song=%lld legacy=%d", static_cast<long long>(song.id), legacy_resolve);
    auto &session = media::MusicSession::get_instance();
    const auto stop_generation = session.playback_stop_generation();
    const auto previous = session.snapshot(false);
    const uint32_t request = ++play_request_;
    ai_agents_music_resolving(request, song.title);
    if (!player_resolving_ && previous.source == media::MusicSource::Netease &&
            (previous.can_pause || previous.state == media::PlayStatus::Paused)) {
        session.clear_proxy_fallback();
        AudioPlaybackHelper::call_function_async(AudioPlaybackHelper::FunctionId::Stop);
    }
    player_resolving_ = true;
    pending_voice_resume_ = false;
    player_note_ = "准备播放";
    interruption_epoch_ = 0;
    current_play_url_.clear();
    current_stream_direct_url_.clear();
    local_elapsed_ms_ = 0;
    local_duration_ms_ = song.duration_ms;
    set_elapsed_anchor(0, false);
    update_lyric_tick_timer();
    recent_recorded_song_ = 0;
    lyrics_.clear();
    lyric_target_y_ = -1;
    lyric_song_id_ = 0;
    lyric_local_url_.clear();
    lyric_loading_ = lyric_request_failed_ = lyric_instrumental_ = lyric_synced_ = false;
    active_lyric_idx_ = -1;
    play_state_ = 0;
    buffering_ = false;
    expect_auto_next_ = false;
    media::MusicSession::get_instance().note_netease_meta(song.id, is_song_liked(song.id), "");


    if (is_active_.load(std::memory_order_acquire)) {
        set_view(View::Player);
        update_player_ui();
    }

    const auto gen_ptr = req_gen_;
    const uint32_t gen = req_gen_->load(std::memory_order_acquire);
    const OnlineSong target = song;
    const uint32_t owner = previous.session_epoch;
    const bool high_quality = !legacy_resolve && watch_config::get().netease_high_quality;
    netease_trace::mark(netease_trace::Step::StreamQuality, high_quality, legacy_resolve);

    const bool queued = Display::get_instance().post_backend_task([this, gen_ptr, gen, request, owner, stop_generation, target, legacy_resolve, high_quality,
                                                                 local_url = std::move(local_url)]() {
        if (gen_ptr->load(std::memory_order_acquire) != gen || play_request_ != request) return;
        const std::string dl_url = !local_url.empty() && (!local_url.starts_with("file://sdcard/") || storage::sd_ready()) ? local_url :
            media::MusicDownloader::get_instance().find_downloaded_url(
            target.title, "", target.artist, "netease");
        const std::string cached_url = dl_url.empty() ? media::netease_cache::find_cached_audio_url(target.id) : "";

        bool ok = false;
        bool is_local_file = false;
        bool is_downloaded_file = false;
        bool direct_mp3 = false;
        bool by_song_id = false;
        bool show_toast_on_err = false;
        std::string raw_url, fallback_url, reason;

        const auto route = media::netease_offline::classify_playback_route(
            !dl_url.empty(), !cached_url.empty(), cloud_binding_state());

        if (route == media::netease_offline::PlaybackRouteDecision::PlayDownload) {
            ok = is_local_file = is_downloaded_file = true;
            raw_url = dl_url;
            reason = "已下载";
        } else if (route == media::netease_offline::PlaybackRouteDecision::PlayCache) {
            ok = is_local_file = true;
            raw_url = cached_url;
            reason = "已缓存";
        } else if (route == media::netease_offline::PlaybackRouteDecision::OfflineUncached) {
            reason = "无网络未缓存，需联网播放";
            show_toast_on_err = true;
        } else if (route == media::netease_offline::PlaybackRouteDecision::CloudConnecting) {
            watch_cloud::CloudClient::get_instance().reconnect_now();
            reason = "云端连接中，请稍候重试";
            show_toast_on_err = true;
        } else if (route == media::netease_offline::PlaybackRouteDecision::NeedBind) {
            Display::get_instance().send_display_task([this, gen_ptr, gen, request, stop_generation]() {
                if (gen_ptr->load(std::memory_order_acquire) != gen || play_request_ != request) return;
                player_resolving_ = false;
                ai_agents_music_resolved(request);
                if (media::MusicSession::get_instance().playback_stop_generation() != stop_generation) {
                    player_note_.clear();
                    if (is_active_.load(std::memory_order_acquire)) update_player_ui();
                    return;
                }
                if (is_active_.load(std::memory_order_acquire)) {
                    show_bind_prompt_overlay();
                    update_player_ui();
                }
            });
            return;
        } else {
            char extra[40], payload[44];
            snprintf(extra, sizeof(extra), "song_id=%lld", static_cast<long long>(target.id));
            if (!legacy_resolve) {
                snprintf(payload, sizeof(payload), "netease:stream:%lld", static_cast<long long>(target.id));
                raw_url = watch_cloud::build_signed_device_url("/api/device/music/stream.mp3/beta", extra, payload);
                if (high_quality && !raw_url.empty()) {
                    fallback_url = raw_url;
                    const auto high_url = watch_cloud::build_signed_device_url(
                        "/api/device/music/stream.mp3/beta", std::string(extra) + "&quality=high",
                        std::string(payload) + ":high");
                    if (!high_url.empty()) raw_url = high_url;
                    else fallback_url.clear();
                }
                ok = by_song_id = !raw_url.empty();
            }
            if (!by_song_id) {
                snprintf(payload, sizeof(payload), "netease:url:%lld", static_cast<long long>(target.id));
                const std::string req_url = watch_cloud::build_signed_device_url(
                    "/api/device/netease/song-url", extra, payload);
                int code = 0;
                std::string body;
                const bool ok_http = !req_url.empty() && http_json_call(req_url, HTTP_METHOD_GET, code, body);
                if (!ok_http || code != 200) {
                    if (!is_network_available()) {
                        reason = "无网络未缓存，需联网播放";
                        show_toast_on_err = true;
                    } else if (req_url.empty() && std::time(nullptr) < 1700000000) {
                        reason = "时间同步中，请稍候重试";
                        show_toast_on_err = true;
                    } else {
                        reason = ok_http ? parse_detail_err(body, "获取播放链接失败") : "网络请求失败";
                    }
                } else if (cJSON *root = cJSON_ParseWithOpts(body.c_str(), nullptr, true)) {
                    ok = json_bool(root, "ok", false) && !json_bool(root, "is_trial", false);
                    raw_url = json_str(root, "url");
                    direct_mp3 = json_str(root, "type") == "mp3";
                    reason = json_str(root, "reason");
                    cJSON_Delete(root);
                    if (ok && raw_url.empty()) {
                        ok = false;
                        if (reason.empty()) reason = "无可用音源";
                    }
                } else {
                    reason = "音源返回异常";
                }
            }
        }

        Display::get_instance().send_display_task(
            [this, gen_ptr, gen, request, owner, stop_generation, target, ok, is_local_file, is_downloaded_file,
             direct_mp3, by_song_id, show_toast_on_err,
             raw_url = std::move(raw_url), fallback_url = std::move(fallback_url), reason = std::move(reason)]() {
                if (gen_ptr->load(std::memory_order_acquire) != gen || play_request_ != request) return;
                player_resolving_ = false;
                lib_utils::FunctionGuard clear_pending([request] { ai_agents_music_resolved(request); });
                if (!watch_audio::can_start_music() ||
                        media::MusicSession::get_instance().playback_stop_generation() != stop_generation) {
                    expect_auto_next_ = false;
                    player_note_.clear();
                    if (is_active_.load(std::memory_order_acquire)) update_player_ui();
                    return;
                }
                const auto current = media::MusicSession::get_instance().snapshot(false);
                if (!active_is_online_ || current_online_.id != target.id ||
                        (current.session_epoch != owner && current.source != media::MusicSource::Netease)) return;
                if (!ok) {
                    player_note_ = reason.empty() ? "无法播放此曲" : reason;
                    if (is_active_.load(std::memory_order_acquire)) {
                        update_player_ui();
                        if (show_toast_on_err) show_toast(player_note_.c_str());
                    }
                    return;
                }

                media::MusicSession::get_instance().note_user_action();
                media::MusicSession::get_instance().clear_proxy_fallback();
                if (BtSpeakerHelper::is_available()) {
                    BtSpeakerHelper::call_function_async(BtSpeakerHelper::FunctionId::Pause);
                }

                std::string play_url = raw_url;
                if (is_local_file) {
                    media::netease_cache::arm_stream_cache(0, {}, {}, 0);
                    current_stream_direct_url_.clear();
                    current_use_proxy_ = false;
                    buffering_ = false;
                    buffer_percent_ = 0;
                    media::MusicDownloader::get_instance().set_stream_boost(false);
                } else {
                    current_stream_direct_url_ = by_song_id ? fallback_url : raw_url;
                    const std::string proxy_url = by_song_id ? raw_url : watch_cloud::build_music_proxy_url(raw_url, false);
                    current_use_proxy_ = !proxy_url.empty();
                    if (current_use_proxy_) {
                        play_url = proxy_url;
                        if (!fallback_url.empty()) {
                            media::MusicSession::get_instance().arm_proxy_fallback(proxy_url, fallback_url);
                        } else if (direct_mp3) {
                            media::MusicSession::get_instance().arm_proxy_fallback(proxy_url, raw_url);
                        }
                    }
                    media::netease_cache::arm_stream_cache(target.id, current_use_proxy_ || direct_mp3 ? play_url : "",
                        by_song_id ? fallback_url : (current_use_proxy_ && direct_mp3 ? raw_url : ""),
                        target.duration_ms, target.title);
                    buffering_ = true;
                    buffer_percent_ = 0;
                    media::MusicDownloader::get_instance().set_stream_boost(true);
                    // The cloud stream endpoint permits one active request per device.
                    ESP_LOGI(TAG, "Playback route %s song=%lld", by_song_id ? "song-id" : current_use_proxy_ ? "proxy" : "direct",
                             static_cast<long long>(target.id));
                }

                current_play_url_ = play_url;
                player_note_ = !reason.empty() ? reason : (current_use_proxy_ ? "云端代理" : "网易云直连");
                expect_auto_next_ = true;

                media::TrackItem item{};
                item.track_id = "ne:" + std::to_string(target.id);
                item.title = target.title;
                item.artist = target.artist;
                item.album = target.album;
                item.source_label = "网易云音乐";
                item.source = media::MusicSource::Netease;
                item.url = raw_url;
                if (is_downloaded_file) item.local_url = raw_url;
                item.downloaded = is_downloaded_file;
                media::MusicSession::get_instance().note_watch_track_selected(item, play_url);
                media::MusicSession::get_instance().note_netease_meta(target.id, is_song_liked(target.id),
                    (active_lyric_idx_ >= 0 && active_lyric_idx_ < static_cast<int>(lyrics_.size()))
                        ? lyrics_[active_lyric_idx_].text : "");
                ai_agents_set_local_music_status(true, false, target.title, play_url);

                AudioHelper::PlayUrlConfig cfg{};
                cfg.interrupt = true;
                AudioPlaybackHelper::call_function_async(
                    AudioPlaybackHelper::FunctionId::Play, play_url, BROOKESIA_DESCRIBE_TO_JSON(cfg).as_object(),
                    [play_url](service::FunctionResult &&res) {
                        if (!res.success) {
                            media::MusicSession::get_instance().note_watch_playback(play_url, "Idle", 0, 0, true);
                        }
                    });
                if (refresh_timer_) lv_timer_resume(refresh_timer_);
                if (is_active_.load(std::memory_order_acquire)) update_player_ui();
            });
    });
    if (!queued) {
        player_resolving_ = false;
        ai_agents_music_resolved(request);
        player_note_ = "请稍后重试";
        if (is_active_.load(std::memory_order_acquire)) update_player_ui();
    }
}

void ScreenNetease::download_or_promote_song(const OnlineSong &song, bool toggle)
{
    // Bind to the card at the tap, but don't pin the mount across network requests.
    const auto sd_generation = storage::sd_generation();
    if (song.id <= 0 || is_song_downloaded(song.title, song.artist)) return;
    if (!pending_download_title_.empty()) return;
    const auto auto_dl = media::netease_cache::auto_download_status();
    if (auto_dl.active && auto_dl.song_id == song.id) {
        if (!toggle) return;
        media::netease_cache::cancel_stream_auto_download(song.id);
        update_downloads(media::MusicDownloader::get_instance().status());
        if (is_active_.load(std::memory_order_acquire)) {
            if (view_ == View::Menu) rebuild_active_tab();
            else if (view_ == View::SearchResults) rebuild_search_results();
            else if (view_ == View::Player && more_open_) set_more_popup(true);
            show_toast("已取消下载", 1400);
        }
        return;
    }
    const auto dl = media::MusicDownloader::get_instance().status();
    if (dl.state == media::DownloadState::Downloading && dl.song_name == song.title) {
        if (!toggle) return;
        media::MusicDownloader::get_instance().pause();
        if (is_active_.load(std::memory_order_acquire)) {
            if (view_ == View::Menu) rebuild_active_tab();
            else if (view_ == View::SearchResults) rebuild_search_results();
            else if (view_ == View::Player && more_open_) set_more_popup(true);
        }
        return;
    }
    if (!storage::sd_ready()) {
        if (is_active_.load()) show_toast(storage::sd_unavailable_message());
        return;
    }
    if ((dl.state == media::DownloadState::Downloading && dl.song_name != song.title) ||
        (auto_dl.active && auto_dl.song_id != song.id)) {
        if (is_active_.load(std::memory_order_acquire)) show_toast("已有其他下载任务", 1500);
        return;
    }

    last_dl_done_seen_ = false;
    pending_download_song_id_ = song.id;
    pending_download_title_ = song.title.empty() ? "正在下载" : song.title;
    update_downloads(dl);
    if (is_active_.load(std::memory_order_acquire) && view_ == View::Player && more_open_) set_more_popup(true);
    const auto gen_ptr = req_gen_;
    const uint32_t gen = req_gen_->load(std::memory_order_acquire);
    const OnlineSong target = song;
    const bool high_quality = watch_config::get().netease_high_quality;

    const bool queued = Display::get_instance().post_backend_task([this, gen_ptr, gen, target, high_quality, sd_generation]() {
        if (gen_ptr->load(std::memory_order_acquire) != gen) return;
        std::string promoted_url;
        const auto record_quality = [target, high_quality](std::string metadata) {
            auto *root = cJSON_Parse(metadata.c_str());
            if (!cJSON_IsObject(root)) {
                cJSON_Delete(root);
                root = cJSON_CreateObject();
            }
            if (!root) return std::string{};
            cJSON_DeleteItemFromObjectCaseSensitive(root, "audio_quality");
            cJSON_AddStringToObject(root, "audio_quality", high_quality ? "high" : "standard");
            if (!cJSON_GetObjectItemCaseSensitive(root, "song_id")) {
                cJSON_AddNumberToObject(root, "song_id", static_cast<double>(target.id));
            }
            char *encoded = cJSON_PrintUnformatted(root);
            std::string result = encoded ? encoded : "";
            cJSON_free(encoded);
            cJSON_Delete(root);
            return result;
        };
        storage::SdAccess card;
        const bool promoted = card && sd_generation == storage::sd_generation() &&
            media::netease_cache::promote_cache_to_download(target.id, target.title, target.artist, high_quality, promoted_url);
        card.reset();
        if (promoted) {
            std::string metadata;
            if (!media::netease_cache::load_cached_lyric(target.id, metadata)) {
                metadata = "{\"song_id\":" + std::to_string(target.id) + "}";
            }
            bool info_saved = false;
            {
                storage::SdAccess sd;
                if (sd && storage::sd_generation() == sd_generation) {
                    info_saved = media::netease_cache::save_download_info("/" + promoted_url.substr(7), record_quality(metadata));
                }
            }
            media::MusicSession::get_instance().scan_local_tracks();
            Display::get_instance().send_display_task([this, gen_ptr, gen, info_saved]() {
                if (gen_ptr->load(std::memory_order_acquire) != gen) return;
                pending_download_song_id_ = 0;
                pending_download_title_.clear();
                scan_offline_songs();
                update_downloads(media::MusicDownloader::get_instance().status());
                if (is_active_.load(std::memory_order_acquire)) {
                    if (view_ == View::Player && more_open_) set_more_popup(true);
                    else if (view_ == View::Menu) rebuild_active_tab();
                    else if (view_ == View::SearchResults) rebuild_search_results();
                    show_toast(info_saved ? "已保存到已下载" : "已下载，歌曲信息保存失败", 1600);
                }
            });
            if (!is_lyric_cache_complete(metadata, target.id) &&
                watch_cloud::CloudClient::get_instance().snapshot().connected) {
                std::string fresh = request_lyric_json(target.id);
                if (is_lyric_cache_complete(fresh, target.id)) {
                    media::netease_cache::refresh_download_lyrics(promoted_url, target.id, sd_generation, record_quality(fresh));
                }
            }
            return;
        }

        /* Same-song listen-while-downloading: attach to the active stream cache so we reuse its
           paced TCP flow with zero extra bandwidth/window contention, and auto-promote on completion. */
        {
            std::string stream_meta;
            if (!media::netease_cache::load_cached_lyric(target.id, stream_meta) &&
                watch_cloud::CloudClient::get_instance().snapshot().connected) {
                stream_meta = request_lyric_json(target.id);
            }
            stream_meta = record_quality(std::move(stream_meta));
            auto fallback = [target, high_quality, stream_meta, sd_generation]() {
                Display::get_instance().post_backend_task([target, high_quality, stream_meta, sd_generation]() {
                    storage::SdAccess sd;
                    if (!sd || sd_generation != storage::sd_generation()) return;
                    auto &dlm = media::MusicDownloader::get_instance();
                    if (!dlm.find_downloaded_url(target.title, "", target.artist, "netease").empty()) return;
                    const auto url = media::netease_cache::signed_offline_audio_url(target.id, high_quality);
                    if (!url.empty()) {
                        (void)dlm.start_or_resume(target.title, url, target.artist, "netease", true, stream_meta);
                    }
                });
            };
            storage::SdAccess sd;
            if (sd && sd_generation == storage::sd_generation() && media::netease_cache::request_stream_auto_download(
                    target.id, target.title, target.artist, high_quality, stream_meta, std::move(fallback))) {
                Display::get_instance().send_display_task([this, gen_ptr, gen]() {
                    if (gen_ptr->load(std::memory_order_acquire) != gen) return;
                    pending_download_song_id_ = 0;
                    pending_download_title_.clear();
                    update_downloads(media::MusicDownloader::get_instance().status());
                    if (is_active_.load(std::memory_order_acquire)) {
                        if (view_ == View::Player && more_open_) set_more_popup(true);
                        else if (view_ == View::Menu) rebuild_active_tab();
                        else if (view_ == View::SearchResults) rebuild_search_results();
                    }
                });
                return;
            }
        }

        const auto cloud_dl = cloud_binding_state();
        if (!media::netease_offline::is_network_available(cloud_dl)) {
            Display::get_instance().send_display_task([this, gen_ptr, gen]() {
                if (gen_ptr->load(std::memory_order_acquire) != gen) return;
                pending_download_song_id_ = 0;
                pending_download_title_.clear();
                update_downloads(media::MusicDownloader::get_instance().status());
                if (is_active_.load(std::memory_order_acquire)) {
                    if (view_ == View::Player && more_open_) set_more_popup(true);
                    show_toast("无网络未缓存，需联网下载");
                }
            });
            return;
        }
        if (!ne_state::binding_active(cloud_dl)) {
            const bool verified = cloud_dl.binding_verified;
            Display::get_instance().send_display_task([this, gen_ptr, gen, verified]() {
                if (gen_ptr->load(std::memory_order_acquire) != gen) return;
                pending_download_song_id_ = 0;
                pending_download_title_.clear();
                update_downloads(media::MusicDownloader::get_instance().status());
                if (is_active_.load(std::memory_order_acquire)) {
                    if (view_ == View::Player && more_open_) set_more_popup(true);
                    if (verified) show_bind_prompt_overlay();
                    else show_toast("云端连接中，请稍候重试");
                }
            });
            return;
        }

        auto metadata = record_quality(request_lyric_json(target.id));
        auto raw_url = media::netease_cache::signed_offline_audio_url(target.id, high_quality);
        Display::get_instance().send_display_task(
            [this, gen_ptr, gen, target, sd_generation, raw_url = std::move(raw_url), metadata = std::move(metadata)]() mutable {
                if (gen_ptr->load(std::memory_order_acquire) != gen) return;
                pending_download_song_id_ = 0;
                pending_download_title_.clear();
                std::string toast_err;
                storage::SdAccess sd;
                if (!sd || sd_generation != storage::sd_generation()) {
                    toast_err = storage::sd_unavailable_message();
                } else if (!raw_url.empty()) {
                    const auto job = media::MusicDownloader::get_instance().start_or_resume(
                        target.title, raw_url, target.artist, "netease", true, std::move(metadata));
                    if (job.state == media::DownloadState::Error || job.state == media::DownloadState::Idle) {
                        toast_err = job.message;
                    }
                } else {
                    toast_err = "无法获取下载地址";
                }
                update_downloads(media::MusicDownloader::get_instance().status());
                if (is_active_.load(std::memory_order_acquire)) {
                    if (view_ == View::Menu) rebuild_active_tab();
                    else if (view_ == View::SearchResults) rebuild_search_results();
                    else if (view_ == View::Player && more_open_) set_more_popup(true);
                    if (!toast_err.empty()) show_toast(toast_err.c_str(), 1800);
                }
            });
    });
    if (!queued) {
        pending_download_song_id_ = 0;
        pending_download_title_.clear();
        update_downloads(media::MusicDownloader::get_instance().status());
        if (is_active_.load(std::memory_order_acquire)) {
            if (view_ == View::Player && more_open_) set_more_popup(true);
            show_toast("请稍后重试", 1400);
        }
    }
}

void ScreenNetease::toggle_player_download()
{
    if (!active_is_online_ || current_online_.id <= 0) return;
    download_or_promote_song(current_online_);
}

void ScreenNetease::toggle_play_pause()
{
    if (!watch_audio::can_start_music()) return;
    const int64_t now_us = esp_timer_get_time();
    if (now_us < toggle_guard_until_us_) return;
    toggle_guard_until_us_ = now_us + 320000LL;
    media::MusicSession::get_instance().note_user_action();

    const auto snap = media::MusicSession::get_instance().snapshot(false);
    if (!active_is_online_ && current_local_.url.starts_with("file://sdcard/") &&
        play_state_ != 1 && !buffering_ && !storage::sd_ready()) {
        show_toast(storage::sd_unavailable_message());
        return;
    }
    if (snap.source == media::MusicSource::Netease && (play_state_ != 0 || buffering_)) {
        // Use the same transport as the notification card. Calling Resume
        // directly leaves XiaoZhi's music state paused after a card pause.
        const bool pause = play_state_ == 1 || buffering_;
        if (!Display::get_instance().post_backend_task([epoch = snap.session_epoch, pause]() {
                media::MusicSession::get_instance().control(pause ? "pause" : "resume", epoch);
            })) {
            toggle_guard_until_us_ = 0;
        }
        return;
    }

    if (!logged_in_ && current_online_.id == 0 && current_local_.url.empty()) {
        if (!offline_songs_.empty()) play_offline_index(0);
        else start_qr_login();
    } else if (active_is_online_ && current_online_.id > 0) {
        resolve_and_play(current_online_);
    } else if (!active_is_online_ && active_idx_ >= 0 && active_idx_ < static_cast<int>(offline_songs_.size())) {
        play_offline_index(active_idx_);
    } else if (!offline_songs_.empty()) {
        play_offline_index(0);
    }
}

void ScreenNetease::play_queued_song(size_t index)
{
    if (!watch_audio::can_start_music()) return;
    if (index >= next_songs_.size()) return;
    if (!playing_queued_song_) {
        pre_queue_online_ = active_is_online_;
        pre_queue_song_ = current_online_;
        playing_queued_song_ = true;
    }
    current_online_ = std::move(next_songs_[index]);
    next_songs_.erase(next_songs_.begin() + index);
    active_is_online_ = true;
    save_playback_queue();
    resolve_and_play(current_online_);
}

std::vector<int> ScreenNetease::playback_order(int size) const
{
    std::vector<int> order(size);
    std::iota(order.begin(), order.end(), 0);
    if (play_mode_ == PlayMode::Shuffle) {
        const auto key = [seed = shuffle_seed_](uint32_t index) {
            uint32_t value = index ^ seed;
            value = (value ^ (value >> 16)) * 0x7FEB352Du;
            value = (value ^ (value >> 15)) * 0x846CA68Bu;
            return value ^ (value >> 16);
        };
        std::sort(order.begin(), order.end(), [&](int a, int b) { return key(a) < key(b); });
    }
    return order;
}

void ScreenNetease::step_track(int delta, bool natural_end)
{
    if (!watch_audio::can_start_music()) return;
    if (delta > 0 && !next_songs_.empty()) {
        play_queued_song(0);
        return;
    }
    if (playing_queued_song_) {
        playing_queued_song_ = false;
        active_is_online_ = pre_queue_online_;
        current_online_ = std::move(pre_queue_song_);
        if (delta < 0) {
            if (active_is_online_ && current_online_.id > 0) {
                save_playback_queue();
                resolve_and_play(current_online_);
            } else if (active_idx_ >= 0) {
                play_offline_index(active_idx_);
            }
            return;
        }
    }
    auto pick_idx = [&](int n, int cur) {
        if (n <= 1) return 0;
        if (play_mode_ == PlayMode::Shuffle) {
            const auto order = playback_order(n);
            const auto found = std::find(order.begin(), order.end(), cur);
            if (found == order.end()) return delta < 0 ? order.back() : order.front();
            return order[(found - order.begin() + delta + n) % n];
        }
        if (cur < 0) return delta < 0 ? n - 1 : 0;
        return (cur + delta + n) % n;
    };

    if (active_is_online_) {
        if (active_songs_.empty()) return;
        const bool online = is_network_available();
        if (online && voice_liked_total_ > 0 && play_mode_ != PlayMode::Shuffle &&
            (active_idx_ >= 0 || current_liked_global_idx_ >= 0)) {
            const int cur_global = active_idx_ >= 0 ? (voice_liked_offset_ + active_idx_) : current_liked_global_idx_;
            const int absolute = (cur_global + delta + voice_liked_total_) % voice_liked_total_;
            const int index = absolute - voice_liked_offset_;
            if (index < 0 || index >= static_cast<int>(active_songs_.size())) {
                if (voice_liked_loading_) return;
                const uint32_t request = play_request_;
                const auto epoch = media::MusicSession::get_instance().snapshot(false).session_epoch;
                const int offset = absolute / kLikedFetchCount * kLikedFetchCount;
                voice_liked_loading_ = Display::get_instance().post_backend_task([this, request, epoch, absolute, offset] {
                    std::string error;
                    int total = 0;
                    auto songs = query_catalog({}, error, offset, 0, nullptr, &total);
                    Display::get_instance().send_display_task([this, request, epoch, index = absolute - offset,
                            offset, total, songs = std::move(songs)]() mutable {
                        if (request != play_request_) return;
                        voice_liked_loading_ = false;
                        if (index >= static_cast<int>(songs.size()) ||
                            media::MusicSession::get_instance().snapshot(false).session_epoch != epoch) return;
                        auto song = songs[index];
                        play_voice_online(std::move(song), std::move(songs), true, {}, offset, total);
                    });
                });
                return;
            }
            active_idx_ = index;
            current_liked_global_idx_ = voice_liked_offset_ + active_idx_;
            current_online_ = active_songs_[active_idx_];
            save_playback_queue();
            resolve_and_play(current_online_);
            return;
        }
        if (online && delta > 0 && play_mode_ != PlayMode::Shuffle && using_playlist_queue_ &&
            active_playlist_id_ > 0 && active_idx_ == static_cast<int>(active_songs_.size()) - 1 &&
            (active_playlist_has_more_ || active_playlist_base_ > 0)) {
            load_playlist_tracks(active_playlist_id_, active_playlist_name_,
                                 active_playlist_has_more_ ? active_playlist_next_offset_ : 0, false,
                                 natural_end ? PlaylistFetch::AutoNext : PlaylistFetch::Next);
            return;
        }
        if (online && delta < 0 && play_mode_ != PlayMode::Shuffle && using_playlist_queue_ &&
            active_playlist_id_ > 0 && active_idx_ == 0 &&
            (active_playlist_base_ > 0 || (active_playlist_has_more_ && active_playlist_total_ > 0))) {
            const int offset = active_playlist_base_ > 0 ? std::max(0, active_playlist_base_ - kLikedFetchCount)
                             : (active_playlist_total_ - 1) / kLikedFetchCount * kLikedFetchCount;
            load_playlist_tracks(active_playlist_id_, active_playlist_name_, offset, false, PlaylistFetch::Previous);
            return;
        }
        if (online && delta > 0 && play_mode_ != PlayMode::Shuffle && using_liked_queue_ && liked_has_more_ &&
            active_idx_ == static_cast<int>(active_songs_.size()) - 1) {
            load_liked_page(liked_next_offset_, false, false, current_online_.id);
            return;
        }
        if (online && play_mode_ == PlayMode::Shuffle && using_liked_queue_ && liked_has_more_ &&
            !liked_loading_ && liked_songs_.size() < 200) {
            load_liked_page(liked_next_offset_, false, false);
        }
        active_idx_ = pick_idx(static_cast<int>(active_songs_.size()), active_idx_);
        if (voice_liked_total_ > 0) current_liked_global_idx_ = voice_liked_offset_ + active_idx_;
        current_online_ = active_songs_[active_idx_];
        save_playback_queue();
        resolve_and_play(current_online_);
        return;
    }
    if (!offline_songs_.empty() && !current_local_.url.empty()) {
        constexpr std::string_view prefix = "file://sdcard/music/netease/";
        const bool downloaded = current_local_.url.starts_with(prefix);
        std::vector<int> indices;
        int current = -1;
        for (int i = 0; i < static_cast<int>(offline_songs_.size()); ++i) {
            if (offline_songs_[i].url.starts_with(prefix) != downloaded) continue;
            if (i == active_idx_) current = static_cast<int>(indices.size());
            indices.push_back(i);
        }
        if (!indices.empty()) play_offline_index(indices[pick_idx(static_cast<int>(indices.size()), current)]);
    }
}

void ScreenNetease::set_volume_direct(int val, bool finished)
{
    volume_ = std::clamp(val, 0, 100);
    if (vol_popup_lbl_) {
        char buf[24];
        snprintf(buf, sizeof(buf), "%d%%", volume_);
        lv_label_set_text(vol_popup_lbl_, buf);
        lv_obj_align(vol_popup_lbl_, LV_ALIGN_TOP_RIGHT, -26, 31);
    }
    const int64_t now = esp_timer_get_time();
    if (finished || now - last_volume_update_us_ >= 45000) {
        last_volume_update_us_ = now;
        GeneralServices::get_instance().set_user_volume(volume_);
    }
}

void ScreenNetease::refresh_playback_status()
{
    if (is_active_.load(std::memory_order_acquire) && view_ == View::Menu &&
        Display::get_instance().is_scroll_or_drag_active()) {
        return;
    }
    if (rebuild_after_scroll_ && is_active_.load() && view_ == View::Menu && list_container_ &&
        !Display::get_instance().pointer_pressed_ && !lv_obj_is_scrolling(list_container_)) {
        rebuild_active_tab();
    }
    refresh_account_if_idle();
    const bool online_now = is_network_available();
    if (online_now != last_online_state_) {
        last_online_state_ = online_now;
        if (is_active_.load(std::memory_order_acquire)) {
            if (view_ == View::Menu) rebuild_active_tab();
            else if (view_ == View::Player) update_player_ui();
        }
    }
    const auto card = storage::sd_generation();
    if (media_sd_generation_ != card) {
        media_sd_generation_ = card;
        offline_songs_.clear();
        cached_song_ids_.clear();
        quality_upgrades_.clear();
        quality_loading_ = false;
        if (!active_is_online_ || (playing_queued_song_ && !pre_queue_online_)) active_idx_ = -1;
        if (storage::sd_ready()) {
            refresh_cached_song_ids();
            scan_offline_songs();
            if (tab_ == Tab::CacheQuality) scan_quality_upgrades();
        }
        if (is_active_.load() && view_ == View::Menu) rebuild_active_tab();
    } else if (storage::sd_ready() && loaded_cache_generation_ != media::netease_cache::cache_generation()) {
        refresh_cached_song_ids();
        scan_offline_songs();
    }
    const auto dl = media::MusicDownloader::get_instance().status();
    update_downloads(dl);
    if (dl.state == media::DownloadState::Done && !last_dl_done_seen_ &&
        dl.final_path.starts_with("/sdcard/music/netease/")) {
        last_dl_done_seen_ = true;
        scan_offline_songs();
    } else if (dl.state == media::DownloadState::Downloading) {
        last_dl_done_seen_ = false;
    }
    if (is_active_.load(std::memory_order_acquire) && view_ == View::Player && more_open_) {
        set_more_popup(true);
    }

    const auto gen_ptr = req_gen_;
    const uint32_t gen = req_gen_->load(std::memory_order_acquire);
    if (esp_timer_get_time() < poll_deadline_us_) return;
    poll_deadline_us_ = esp_timer_get_time() + 1500000;
    const auto poll_id = ++playback_poll_;
    const auto request = play_request_.load();
    const bool queued = GeneralServices::get_playback_status([this, gen_ptr, gen, poll_id, request](const GeneralServices::PlaybackStatus &st) {
        if (gen_ptr->load(std::memory_order_acquire) != gen || poll_id != playback_poll_) return;
        poll_deadline_us_ = 0;
        if (request != play_request_.load()) return;
        auto &session = media::MusicSession::get_instance();
        session.note_watch_playback(st.url, st.state, st.elapsed_ms,
                                    st.url == current_play_url_ ? local_duration_ms_ : 0);
        const auto snap = session.snapshot(false);
        if (snap.source == media::MusicSource::Netease && snap.state == media::PlayStatus::Buffering &&
                (st.state == "Idle" || (!current_play_url_.empty() &&
                 current_play_url_ == snap.play_url && st.url != snap.play_url))) return;
        if (snap.explicitly_stopped) expect_auto_next_ = false;
        if (snap.explicitly_stopped || snap.session_epoch != interruption_epoch_) interruption_epoch_ = 0;
        const int prev_state = play_state_;
        const uint32_t prev_elapsed_ms = local_elapsed_ms_;
        const int next_state = (st.state == "Playing") ? 1 : (st.state == "Paused" ? 2 : 0);
        const bool match_cur = snap.source == media::MusicSource::Netease && !current_play_url_.empty() &&
                               (st.url == current_play_url_ || st.url == current_stream_direct_url_ ||
                                (!st.url.empty() && st.url == snap.play_url));
        const bool changed = (next_state != play_state_) || (buffering_ != snap.buffering) ||
                             (snap.buffering && buffer_percent_ != snap.buffer_percent);

        if (match_cur) {
            if (prev_state != next_state) {
                netease_trace::mark(netease_trace::Step::StreamState, next_state,
                                    static_cast<int>(std::max(prev_elapsed_ms, st.elapsed_ms)));
            }
            if (buffering_ != snap.buffering) {
                netease_trace::mark(netease_trace::Step::StreamBuffer, snap.buffering,
                                    static_cast<int>(snap.buffer_bytes));
            }
            play_state_ = next_state;
            if (!st.url.empty() && st.url == snap.play_url) {
                current_use_proxy_ = st.url.find("/api/device/music/stream.mp3") != std::string::npos;
            }
            buffering_ = snap.buffering;
            buffer_percent_ = snap.buffer_percent;
            if (!buffering_ && !progress_dragging_ && esp_timer_get_time() >= seek_guard_until_us_) {
                local_elapsed_ms_ = st.elapsed_ms;
                set_elapsed_anchor(st.elapsed_ms, play_state_ == 1);
            } else {
                elapsed_anchor_running_ = (play_state_ == 1 && !buffering_ && !progress_dragging_);
            }
            if (local_duration_ms_ == 0 && st.stream_bytes > 0 && next_state != 0) {
                local_duration_ms_ = static_cast<uint32_t>(std::min<uint64_t>(
                    3600000ULL, (st.stream_bytes * 8ULL) /
                        (current_use_proxy_ && st.url.find("&quality=high") == std::string::npos ? 96ULL : 128ULL)));
            }
            const bool net = st.url.starts_with("http://") || st.url.starts_with("https://");
            media::MusicDownloader::get_instance().set_stream_boost(net && (next_state == 1 || buffering_));
            if (expect_auto_next_ && !player_resolving_ && st.state == "Idle" &&
                snap.netease_source_unavailable && snap.netease_song_id == current_online_.id) {
                expect_auto_next_ = false;
                buffering_ = false;
                player_note_ = snap.last_error;
                ai_agents_set_local_music_status(false, false, "", "");
                // Skip at most one unavailable successor after a natural end.
                // A manual choice, a mid-song stall or repeat-one never skips.
                if (auto_next_request_ == request && play_mode_ != PlayMode::SingleLoop &&
                    (!next_songs_.empty() || active_songs_.size() > 1 || liked_has_more_)) {
                    auto_next_request_ = 0;
                    ESP_LOGW(TAG, "Auto-next source unavailable, advancing once");
                    step_track(1);
                }
                if (is_active_.load(std::memory_order_acquire)) update_player_ui();
                return;
            }
            if (current_use_proxy_ && expect_auto_next_ && !player_resolving_ && st.state == "Idle" &&
                    std::max(prev_elapsed_ms, st.elapsed_ms) < 1000 && st.url.find("/stream.mp3/beta?") != std::string::npos) {
                resolve_and_play(current_online_, true);
                return;
            }
            if (next_state == 1 && local_elapsed_ms_ > 1000 && active_is_online_ &&
                    current_online_.id > 0 && current_online_.id != recent_recorded_song_) {
                recent_recorded_song_ = current_online_.id;
                last_offline_url_.clear();
                std::erase_if(recent_plays_, [this](const auto &song) { return song.id == current_online_.id; });
                recent_plays_.insert(recent_plays_.begin(), current_online_);
                if (recent_plays_.size() > 20) recent_plays_.resize(20);
                save_recent_plays();
                if (tab_ == Tab::Recent) rebuild_active_tab();
            }
            if (next_state == 1 && local_elapsed_ms_ > 1000 && !active_is_online_ &&
                    !current_local_.url.empty() && last_offline_url_ != current_local_.url) {
                last_offline_url_ = current_local_.url;
                if (ne_uid_ > 0) save_recent_plays();
            }
            if (!buffering_ && next_state == 1 && local_elapsed_ms_ > 2500 && active_is_online_ &&
                    lyric_song_id_ != current_online_.id && (!net || snap.buffer_bytes >= 65536)) {
                fetch_song_lyric(current_online_.id);
            }
            if (prev_state == 1 && next_state == 0 && expect_auto_next_ && !player_resolving_ && !buffering_) {
                expect_auto_next_ = false;
                const uint32_t played_ms = std::max(prev_elapsed_ms, st.elapsed_ms);
                if (net && current_online_.duration_ms > played_ms &&
                        current_online_.duration_ms - played_ms > 3000 && player_note_ != "VIP试听片段") {
                    netease_trace::mark(netease_trace::Step::StreamInterrupted, static_cast<int>(played_ms),
                                        static_cast<int>(current_online_.duration_ms));
                    local_elapsed_ms_ = played_ms;
                    interruption_epoch_ = snap.session_epoch;
                    interruption_seen_ = false;
                    ai_agents_set_local_music_status(false, false, "", "");
                    if (is_active_.load(std::memory_order_acquire)) update_player_ui();
                    return;
                }
                if (play_mode_ == PlayMode::SingleLoop) {
                    if (active_is_online_ && current_online_.id > 0) resolve_and_play(current_online_);
                    else if (!active_is_online_ && active_idx_ >= 0) play_offline_index(active_idx_);
                } else {
                    const auto ended_id = current_online_.id;
                    step_track(1, true);
                    if (active_is_online_ && current_online_.id != ended_id && play_request_ != request) {
                        auto_next_request_ = play_request_.load();
                    }
                }
                return;
            }
        } else if (snap.source == media::MusicSource::Netease && !player_resolving_ &&
                   !st.url.empty() && st.url == snap.play_url) {
            play_state_ = next_state;
            current_play_url_ = st.url;
            if (!snap.title.empty() && current_online_.title.empty() && current_local_.title.empty()) {
                active_is_online_ = !st.url.starts_with("file://");
                if (active_is_online_) {
                    current_online_.id = snap.netease_song_id;
                    current_online_.title = snap.title;
                    current_online_.artist = snap.artist;
                    current_online_.liked = snap.netease_liked;
                } else {
                    current_local_.title = snap.title;
                    current_local_.artist = snap.artist;
                    current_local_.url = st.url;
                }
            }
            buffering_ = snap.buffering;
            buffer_percent_ = snap.buffer_percent;
            local_elapsed_ms_ = st.elapsed_ms;
            set_elapsed_anchor(st.elapsed_ms, play_state_ == 1 && !buffering_);
        } else if (!player_resolving_) {
            play_state_ = 0;
            buffering_ = false;
            expect_auto_next_ = false;
            set_elapsed_anchor(local_elapsed_ms_, false);
        }

        update_lyric_tick_timer();
        if (play_state_ == 1 || !lyrics_.empty()) {
            sync_active_lyric_line();
        }
        if (!is_active_.load(std::memory_order_acquire)) {
            if (refresh_timer_ && play_state_ != 1 && !expect_auto_next_) {
                lv_timer_pause(refresh_timer_);
            }
            return;
        }
        if (view_ == View::Player) {
            if (changed) update_player_ui();
            else update_player_progress();
        } else if (view_ == View::Lyrics) {
            set_lyric_time(lyric_time_lbl_, local_elapsed_ms_, local_duration_ms_);
            if (changed) update_lyrics_ui(false);
            else if (lyrics_manual_scroll_until_us_ != 0 && esp_timer_get_time() >= lyrics_manual_scroll_until_us_) {
                center_active_lyric();
            }
        } else if (view_ == View::Menu && changed) {
            update_now_playing_pill();
        }
    });
    if (!queued) poll_deadline_us_ = 0;
}

bool ScreenNetease::handle_media_control(const std::string &action)
{
    if (action == "next" || action == "previous" || action == "prev" || action == "like" ||
        action == "sync" || action == "play" || action == "resume") {
        const auto gen_ptr = req_gen_;
        const uint32_t gen = req_gen_->load(std::memory_order_acquire);
        return Display::get_instance().send_display_task([this, gen_ptr, gen, action]() {
            if (gen_ptr->load(std::memory_order_acquire) != gen) return;
            if (action == "sync") {
                const auto snap = media::MusicSession::get_instance().snapshot(false);
                if (snap.source != media::MusicSource::Netease || player_resolving_) return;
                expect_auto_next_ = snap.can_pause && !snap.explicitly_stopped;
                // Discard a status query issued before the command completed.
                ++playback_poll_;
                poll_deadline_us_ = 0;
                if (expect_auto_next_ && refresh_timer_) lv_timer_resume(refresh_timer_);
                refresh_playback_status();
            } else if (action == "play" || action == "resume") resume_voice_player();
            else if (action == "next") step_track(1);
            else if (action == "previous" || action == "prev") step_track(-1);
            else if (action == "like") {
                if (active_is_online_ && current_online_.id > 0) {
                    perform_like_toggle(!is_song_liked(current_online_.id));
                }
            }
        });
    }
    return false;
}
