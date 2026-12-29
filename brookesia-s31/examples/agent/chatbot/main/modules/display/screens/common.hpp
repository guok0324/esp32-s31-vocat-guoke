/*
 * SPDX-FileCopyrightText: 2026 Espressif Systems (Shanghai) CO LTD
 *
 * SPDX-License-Identifier: CC0-1.0
 */
#pragma once

#include <string_view>

#include "brookesia/lib_utils/describe_helpers.hpp"

enum class DisplayScreen {
    Emote,
    ControlCenter,
    Notifications,
    MinusOne,
    Settings,
    Launcher,
    Camera,
    Album,
    Wifi,
    WifiList,
    Music,
    Files,
    Stopwatch,
    Timer,
    Alarm,
    Weather,
    Game,
    Memo,
    Woodfish,
    Netease,
    DoodleMail,
    About,
    Max,
};

enum class DisplayAction {
    ScrollLeft,
    ScrollRight,
    ScrollUp,
    ScrollDown,
    EdgeScrollLeft,
    EdgeScrollRight,
    EdgeScrollUp,
    EdgeScrollDown,
    OpenControlCenter,
    OpenNotifications,
    OpenMinusOne,
    OpenSettings,
    OpenCamera,
    OpenAlbum,
    OpenWifi,
    OpenWifiList,
    OpenWifiInfo,
    OpenMusic,
    OpenFiles,
    OpenStopwatch,
    OpenTimer,
    OpenAlarm,
    OpenWeather,
    OpenGame,
    OpenMemo,
    OpenWoodfish,
    OpenNetease,
    OpenDoodleMail,
    OpenAbout,
    BackToEmote,
    BackToLauncher,
    BackToMusic,
    BackToNetease,
    BackToCamera,
    BackToControlCenter,
    BackToNotifications,
    BackToMinusOne,
    Max,
};

BROOKESIA_DESCRIBE_ENUM(
    DisplayScreen, Emote, ControlCenter, Notifications, MinusOne, Settings, Launcher, Camera, Album, Wifi, WifiList,
    Music, Files, Stopwatch, Timer, Alarm, Weather, Game, Memo, Woodfish, Netease, DoodleMail, About, Max
)
BROOKESIA_DESCRIBE_ENUM(
    DisplayAction, ScrollLeft, ScrollRight, ScrollUp, ScrollDown, EdgeScrollLeft, EdgeScrollRight, EdgeScrollUp,
    EdgeScrollDown, OpenControlCenter, OpenNotifications, OpenMinusOne, OpenSettings, OpenCamera, OpenAlbum,
    OpenWifi, OpenWifiList, OpenWifiInfo, OpenMusic, OpenFiles, OpenStopwatch, OpenTimer, OpenAlarm, OpenWeather,
    OpenGame, OpenMemo, OpenWoodfish, OpenNetease, OpenDoodleMail, OpenAbout, BackToEmote, BackToLauncher, BackToMusic,
    BackToNetease, BackToCamera, BackToControlCenter, BackToNotifications, BackToMinusOne, Max
)

#include <cmath>
#include <cstdio>
#include <cstring>
#include <vector>
#include <algorithm>

#include "lvgl.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "mbedtls/base64.h"
#include "esp_jpeg_enc.h"

extern "C" bool brookesia_emote_get_frozen_frame(const uint8_t **data, uint32_t *w, uint32_t *h);

/* Segoe MDL2 vector icon macros (rendered via font_icons @20px / font_icons_28 @28px) */
#define WI_WIFI     "\xEE\x9C\x81"
#define WI_BT       "\xEE\x9C\x82"
#define WI_DISPLAY  "\xEE\x9C\x86"
#define WI_PEN      "\xEE\x9C\x8F"
#define WI_PLUS     "\xEE\x9C\x90"
#define WI_CLOSE    "\xEE\x9C\x91"
#define WI_SETTINGS "\xEE\x9C\x93"
#define WI_VIDEO    "\xEE\x9C\x94"
#define WI_STOP     "\xEE\x9C\x9A"
#define WI_MIC      "\xEE\x9C\xA0"
#define WI_SEARCH   "\xEE\x9C\xA1"
#define WI_CAMERA   "\xEE\x9C\xA2"
#define WI_REFRESH  "\xEE\x9C\xAC"
#define WI_MINUS    "\xEE\x9C\xB8"
#define WI_CHECK    "\xEE\x9C\xBE"
#define WI_DELETE   "\xEE\x9D\x8D"
#define WI_SAVE     "\xEE\x9D\x8E"
#define WI_MUTE     "\xEE\x9D\x8F"
#define WI_BACKSP   "\xEE\x9D\x90"
#define WI_CLOUD    "\xEE\x9D\x93"
#define WI_KEYB     "\xEE\x9D\xA5"
#define WI_SOUND    "\xEE\x9D\xA7"
#define WI_PLAY     "\xEE\x9D\xA8"
#define WI_PAUSE    "\xEE\x9D\xA9"
#define WI_BACK     "\xEE\x9D\xAB"
#define WI_CHEV_R   "\xEE\x9D\xAC"
#define WI_POWER    "\xEE\x9F\xA8"
#define WI_GAME     "\xEE\x9F\xBC"
#define WI_CLOCK    "\xEE\xA0\xA3"
#define WI_PREV     "\xEE\xA2\x92"
#define WI_NEXT     "\xEE\xA2\x93"
#define WI_CHAT     "\xEE\xA2\xBD"
#define WI_MUSIC    "\xEE\xA3\x96"
#define WI_FOLDER   "\xEE\xA3\xB2"
#define WI_TIMER    "\xEE\xA4\x96"
#define WI_PICTURES "\xEE\xA4\x9B"
#define WI_INFO     "\xEE\xA5\x86"
#define WI_ALBUM    "\xEE\xAE\x9F"
#define WI_HEADPH   "\xEE\xB1\x8F"
#define WI_MOON      "\xEE\x9C\x88"
#define WI_TASKS     "\xEE\x9C\x9D"
#define WI_DEVICE_PC "\xEE\x9D\xB0"
#define WI_THEME     "\xEE\x9D\xB1"
#define WI_GLOBE     "\xEE\x9D\xB4"
#define WI_HEADSET   "\xEE\x9F\xB6"
#define WI_TOUCH     "\xEE\xA0\x95"
#define WI_BATTERY   "\xEE\xA1\x90"
#define WI_BOLT      "\xEE\xA5\x85"
#define WI_SLIDERS   "\xEE\xA7\xA9"
#define WI_SHIELD    "\xEE\xA8\x98"
#define WI_BULB      "\xEE\xAA\x80"
#define WI_QRCODE    "\xEE\xB4\x94"

namespace watch_ui {

/* Dark-groove palette: pure black glass, capsules only slightly brighter than the void,
   colour reserved for icon discs and status dots. All five values sit on RGB565 steps so
   solid fills never band on the 16-bit panel. */
constexpr uint32_t C_BG            = 0x000000;
constexpr uint32_t C_SURFACE       = 0x1C1C21; /* capsule body: ~11% above black */
constexpr uint32_t C_SURFACE_HI    = 0x2B2D36; /* focused capsule */
constexpr uint32_t C_SURFACE_PRESS = 0x33363F; /* instant press feedback */
constexpr uint32_t C_TRACK         = 0x1C1C21; /* slider / progress groove */
constexpr uint32_t C_BORDER        = 0x3A3D48; /* only used around accent discs now */
constexpr uint32_t C_TEXT          = 0xF2F2F7;
constexpr uint32_t C_SUB           = 0x8E8E93;
constexpr uint32_t C_BLUE          = 0x29B6F6;
constexpr uint32_t C_CYAN          = 0x00BCD4;
constexpr uint32_t C_TEAL          = 0x26A69A;
constexpr uint32_t C_GREEN         = 0x22C55E;
constexpr uint32_t C_AMBER         = 0xFFD54F;
constexpr uint32_t C_CORAL         = 0xFF6B6B;
constexpr uint32_t C_PURPLE        = 0x7C6BF0;

inline void style_card(lv_obj_t *obj, uint32_t bg = C_SURFACE, int radius = 20, uint32_t border = 0)
{
    lv_obj_remove_style_all(obj);
    lv_obj_set_style_bg_color(obj, lv_color_hex(bg), 0);
    lv_obj_set_style_bg_opa(obj, LV_OPA_COVER, 0);
    lv_obj_set_style_border_width(obj, border ? 1 : 0, 0);
    if (border) {
        lv_obj_set_style_border_color(obj, lv_color_hex(border), 0);
    }
    lv_obj_set_style_radius(obj, radius, 0);
    lv_obj_set_style_pad_all(obj, 0, 0);
    lv_obj_remove_flag(obj, LV_OBJ_FLAG_SCROLLABLE);
}

/* Zero-overhead instant press feedback (no transition timers, 60 FPS safe on S31). */
inline void attach_press_style(lv_obj_t *obj, uint32_t pressed_bg = C_SURFACE_HI)
{
    lv_obj_set_style_bg_color(obj, lv_color_hex(pressed_bg), LV_STATE_PRESSED);
}

inline void slide_in_y(lv_obj_t *target, int32_t offset_y = 18, uint32_t ms = 160)
{
    if (target == nullptr) {
        return;
    }
    lv_obj_set_style_translate_y(target, offset_y, 0);
    lv_anim_t a;
    lv_anim_init(&a);
    lv_anim_set_var(&a, target);
    lv_anim_set_time(&a, ms);
    lv_anim_set_path_cb(&a, lv_anim_path_ease_out);
    lv_anim_set_exec_cb(&a, [](void *var, int32_t v) {
        lv_obj_set_style_translate_y(static_cast<lv_obj_t *>(var), v, 0);
    });
    lv_anim_set_values(&a, offset_y, 0);
    if (!lv_anim_start(&a)) lv_obj_set_style_translate_y(target, 0, 0);
}

inline void slide_in_x(lv_obj_t *target, int32_t offset_x = 24, uint32_t ms = 160)
{
    if (target == nullptr) {
        return;
    }
    lv_obj_set_style_translate_x(target, offset_x, 0);
    lv_anim_t a;
    lv_anim_init(&a);
    lv_anim_set_var(&a, target);
    lv_anim_set_time(&a, ms);
    lv_anim_set_path_cb(&a, lv_anim_path_ease_out);
    lv_anim_set_exec_cb(&a, [](void *var, int32_t v) {
        lv_obj_set_style_translate_x(static_cast<lv_obj_t *>(var), v, 0);
    });
    lv_anim_set_values(&a, offset_x, 0);
    if (!lv_anim_start(&a)) lv_obj_set_style_translate_x(target, 0, 0);
}

/* Opaque full-screen panel slide (restores LVGL 9 opaque occlusion culling vs translate_x). */
inline void slide_in_panel_x(lv_obj_t *panel, int32_t offset_x = 24, uint32_t ms = 130)
{
    if (panel == nullptr) {
        return;
    }
    lv_anim_delete(panel, nullptr);
    lv_obj_set_x(panel, offset_x);
    lv_anim_t a;
    lv_anim_init(&a);
    lv_anim_set_var(&a, panel);
    lv_anim_set_time(&a, ms);
    lv_anim_set_path_cb(&a, lv_anim_path_ease_out);
    lv_anim_set_exec_cb(&a, [](void *var, int32_t v) {
        lv_obj_set_x(static_cast<lv_obj_t *>(var), v);
    });
    lv_anim_set_values(&a, offset_x, 0);
    if (!lv_anim_start(&a)) lv_obj_set_x(panel, 0);
}

/* Map CJK/fullwidth punctuation & check target LVGL font glyph coverage so song titles
   and BT peer names never render garbled placeholder boxes on watch_ui fonts. */
inline std::string sanitize_text(const std::string &in, const lv_font_t *font = nullptr)
{
    std::string out;
    out.reserve(in.size());
    const size_t n = in.size();
    size_t i = 0;
    while (i < n) {
        const uint8_t c0 = static_cast<uint8_t>(in[i]);
        uint32_t cp = 0;
        size_t len = 1;
        if (c0 < 0x80) {
            cp = c0;
            len = 1;
        } else if ((c0 & 0xE0) == 0xC0 && i + 1 < n) {
            cp = ((c0 & 0x1F) << 6) | (static_cast<uint8_t>(in[i + 1]) & 0x3F);
            len = 2;
        } else if ((c0 & 0xF0) == 0xE0 && i + 2 < n) {
            cp = ((c0 & 0x0F) << 12) |
                 ((static_cast<uint8_t>(in[i + 1]) & 0x3F) << 6) |
                 (static_cast<uint8_t>(in[i + 2]) & 0x3F);
            len = 3;
        } else if ((c0 & 0xF8) == 0xF0 && i + 3 < n) {
            cp = ((c0 & 0x07) << 18) |
                 ((static_cast<uint8_t>(in[i + 1]) & 0x3F) << 12) |
                 ((static_cast<uint8_t>(in[i + 2]) & 0x3F) << 6) |
                 (static_cast<uint8_t>(in[i + 3]) & 0x3F);
            len = 4;
        } else {
            ++i;
            continue;
        }

        const char *mapped = nullptr;
        switch (cp) {
        case 0x3000: mapped = " "; break;     /* ideographic space */
        case 0x3001: mapped = ","; break;     /* 、 */
        case 0x3002: mapped = "."; break;     /* 。 */
        case 0xFF0C: mapped = ","; break;     /* ， */
        case 0xFF0E: mapped = "."; break;     /* ． */
        case 0xFF1A: mapped = ":"; break;     /* ： */
        case 0xFF1B: mapped = ";"; break;     /* ； */
        case 0xFF01: mapped = "!"; break;     /* ！ */
        case 0xFF1F: mapped = "?"; break;     /* ？ */
        case 0xFF08: case 0x3008: case 0x300A: mapped = "("; break; /* （〈《 */
        case 0xFF09: case 0x3009: case 0x300B: mapped = ")"; break; /* ）〉》 */
        case 0x3010: case 0x300C: case 0x300E: case 0xFF3B: mapped = "["; break; /* 【「『［ */
        case 0x3011: case 0x300D: case 0x300F: case 0xFF3D: mapped = "]"; break; /* 】」』］ */
        case 0x2014: case 0x2013: case 0xFF0D: mapped = "-"; break; /* — – － */
        case 0x2026: mapped = "..."; break;   /* … */
        case 0x00B7: case 0x2022: case 0x30FB: mapped = " - "; break; /* · • ・ */
        case 0x201C: case 0x201D: mapped = "\""; break;
        case 0x2018: case 0x2019: mapped = "'"; break;
        case 0xFF5E: mapped = "~"; break;
        case 0xFF0F: mapped = "/"; break;
        default: break;
        }

        if (mapped != nullptr) {
            out.append(mapped);
        } else if (cp >= 0xFF01 && cp <= 0xFF5E) {
            out.push_back(static_cast<char>(cp - 0xFEE0));
        } else if (cp < 0x20) {
            if (cp == '\n' || cp == '\t') {
                out.push_back(' ');
            }
        } else if (cp >= 0x20 && cp <= 0x7E) {
            out.push_back(static_cast<char>(cp));
        } else if (font != nullptr) {
            lv_font_glyph_dsc_t gdsc{};
            if (lv_font_get_glyph_dsc(font, &gdsc, cp, 0) && !gdsc.is_placeholder) {
                out.append(in, i, len);
            } else if (cp >= 0x1F000) {
                /* Skip unsupported emoji cleanly instead of drawing garbled box */
            } else {
                out.push_back(' ');
            }
        } else if (cp >= 0x1F000) {
            /* Strip unsupported emoji while preserving full UTF-8 script coverage */
        } else {
            out.append(in, i, len);
        }
        i += len;
    }
    /* Collapse repeated spaces and trim */
    std::string clean;
    clean.reserve(out.size());
    bool prev_sp = true;
    for (char ch : out) {
        if (ch == ' ') {
            if (!prev_sp) {
                clean.push_back(' ');
                prev_sp = true;
            }
        } else {
            clean.push_back(ch);
            prev_sp = false;
        }
    }
    while (!clean.empty() && clean.back() == ' ') {
        clean.pop_back();
    }
    return clean;
}

inline std::string normalize_lyric_text(const std::string &in)
{
    return sanitize_text(in, nullptr);
}

inline uint32_t battery_color(int pct, bool charging)
{
    if (charging) return C_GREEN;
    if (pct >= 0 && pct <= 20) return C_CORAL;
    if (pct >= 0 && pct <= 45) return C_AMBER;
    return C_GREEN;
}

} // namespace watch_ui

namespace round_ui {

constexpr int kScreenSize = 360;
constexpr int kCenter = kScreenSize / 2;
constexpr int kGlassRadius = kScreenSize / 2;
constexpr int kDefaultMargin = 12; /* r_safe = 168 */

/* Usable half-width inside the circular bezel at scanline y. */
static inline int safe_half_width(int y, int margin = kDefaultMargin)
{
    const int r = kGlassRadius - margin;
    if (r <= 0) {
        return 0;
    }
    const int dy = y - kCenter;
    const int rem = r * r - dy * dy;
    if (rem <= 0) {
        return 0;
    }
    return static_cast<int>(std::sqrt(static_cast<double>(rem)));
}

/* Inscribed horizontal safe area for a widget spanning [y, y + h). */
static inline lv_area_t safe_band(int y, int h, int margin = kDefaultMargin)
{
    const int y_end = (h > 0) ? (y + h - 1) : y;
    const int hw = std::min(safe_half_width(y, margin), safe_half_width(y_end, margin));
    return lv_area_t{
        static_cast<int32_t>(kCenter - hw),
        static_cast<int32_t>(y),
        static_cast<int32_t>(kCenter + hw - 1),
        static_cast<int32_t>(y_end),
    };
}

static inline int fit_control_x(int x, int y, int w, int h)
{
    const auto band = safe_band(y, h);
    const int last_x = band.x2 - w + 1;
    return band.x1 <= last_x ? std::clamp(x, static_cast<int>(band.x1), last_x) : x;
}

/* Check whether all four corners of a rectangle lie inside the safe circle. */
static inline bool is_rect_in_safe_circle(int x, int y, int w, int h, int margin = kDefaultMargin)
{
    const int r = kGlassRadius - margin;
    if (r <= 0 || w <= 0 || h <= 0) {
        return false;
    }
    const int r2 = r * r;
    const int xs[2] = {x - kCenter, x + w - 1 - kCenter};
    const int ys[2] = {y - kCenter, y + h - 1 - kCenter};
    for (int dx : xs) {
        for (int dy : ys) {
            if (dx * dx + dy * dy > r2) {
                return false;
            }
        }
    }
    return true;
}

} // namespace round_ui

#if LV_USE_SNAPSHOT
/* Snapshot the active LVGL screen, downsample 2x to 180x180 and print it as base64.
 * The line format is "[TAG] BEGIN <w> <h> <bytes>" ... "[TAG] END", decoded by mon2.py + dec_shot.py. */
static inline void dump_screen_jpeg(const char *tag)
{
    lv_obj_update_layout(lv_screen_active());
    lv_obj_invalidate(lv_screen_active());
    lv_refr_now(lv_display_get_default());
    vTaskDelay(pdMS_TO_TICKS(120));

    lv_draw_buf_t *buf = lv_snapshot_take(lv_screen_active(), LV_COLOR_FORMAT_RGB565);
    if (buf == nullptr) {
        ESP_LOGE("SHOT", "snapshot failed");
        return;
    }

    const int w = static_cast<int>(buf->header.w);
    const int h = static_cast<int>(buf->header.h);
    const uint32_t stride = buf->header.stride;
    const size_t src_len = static_cast<size_t>(stride) * h;

    /* Hardware JPEG encode: the raw RGB565 frame is 240 KB, far too slow to push
     * through a 115200 baud console. A q=80 JPEG is ~15-25 KB and keeps the full
     * resolution, which is what a UI review needs. */
    jpeg_enc_config_t cfg = DEFAULT_JPEG_ENC_CONFIG();
    cfg.width = w;
    cfg.height = h;
    cfg.src_type = JPEG_PIXEL_FORMAT_RGB565_LE;
    cfg.subsampling = JPEG_SUBSAMPLE_420;
    cfg.quality = 80;
    cfg.task_enable = false;

    jpeg_enc_handle_t enc = nullptr;
    if (jpeg_enc_open(&cfg, &enc) != JPEG_ERR_OK || enc == nullptr) {
        ESP_LOGE("SHOT", "jpeg_enc_open failed");
        lv_draw_buf_destroy(buf);
        return;
    }

    std::vector<uint8_t> jpeg(static_cast<size_t>(w) * h / 2);
    int jpeg_len = 0;
    jpeg_error_t err = jpeg_enc_process(enc, buf->data, static_cast<int>(src_len), jpeg.data(),
                                        static_cast<int>(jpeg.size()), &jpeg_len);
    jpeg_enc_close(enc);
    lv_draw_buf_destroy(buf);
    if (err != JPEG_ERR_OK || jpeg_len <= 0) {
        ESP_LOGE("SHOT", "jpeg_enc_process failed: %d", static_cast<int>(err));
        return;
    }

    size_t encoded_len = 0;
    mbedtls_base64_encode(nullptr, 0, &encoded_len, jpeg.data(), static_cast<size_t>(jpeg_len));
    std::vector<uint8_t> encoded(encoded_len + 8);
    if (mbedtls_base64_encode(encoded.data(), encoded.size(), &encoded_len, jpeg.data(), static_cast<size_t>(jpeg_len)) != 0) {
        ESP_LOGE("SHOT", "base64 failed");
        return;
    }

    ESP_LOGI("SHOT", "%s: %dx%d jpeg=%u base64=%u", tag, w, h, static_cast<unsigned>(jpeg_len),
             static_cast<unsigned>(encoded_len));
    printf("[%s] JPG %u\n", tag, static_cast<unsigned>(encoded_len));
    int line_index = 0;
    for (size_t i = 0; i < encoded_len; i += 300) {
        size_t chunk = std::min<size_t>(300, encoded_len - i);
        printf("%d:%.*s\n", line_index++, static_cast<int>(chunk),
               reinterpret_cast<const char *>(encoded.data() + i));
        fflush(stdout);
        vTaskDelay(pdMS_TO_TICKS(3));
    }
    printf("[%s] END\n", tag);
    fflush(stdout);
}
#endif
