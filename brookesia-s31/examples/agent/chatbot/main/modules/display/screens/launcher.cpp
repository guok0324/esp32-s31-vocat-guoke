/*
 * SPDX-FileCopyrightText: 2026 Espressif Systems (Shanghai) CO LTD
 *
 * SPDX-License-Identifier: CC0-1.0
 */
#include "launcher.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <ctime>
#include <iterator>
#include <string>

#include "esp_log.h"
#include "esp_heap_caps.h"
#include "esp_timer.h"
#include "src/draw/snapshot/lv_snapshot.h"
#include "src/misc/cache/instance/lv_image_cache.h"

#include "private/utils.hpp"
#include "brookesia/service_helper.hpp"
#include "modules/cloud/intercom.hpp"
#include "modules/diag/netease_trace.hpp"
#include "modules/display/display.hpp"
#include "modules/display/ui/ui_theme.hpp"
#include "modules/display/ui/ui_transition.hpp"
#include "modules/display/ui/ui_widgets.hpp"
#include "modules/power/battery.hpp"
#include "modules/power/clock_sync.hpp"

#define UI_DEBUG_SHOT 0

using namespace esp_brookesia;
using WifiHelper = service::helper::Wifi;
using BtSpeakerHelper = service::helper::BtSpeaker;

extern lv_font_t font_ui_14;
extern lv_font_t font_ui_20;
extern lv_font_t font_icons;
extern lv_font_t font_icons_28;

namespace {

constexpr int kReturnPreviewSize = round_ui::kScreenSize / 2;
constexpr uint32_t kNeteaseIconHoldMs = 55;

struct Entry {
    const char *icon;
    const char *title;
    const char *subtitle;
    uint32_t tint;
    const char *action;
};

const Entry kEntries[] = {
    {WI_CHAT,     "对话", "语音交互",     watch_ui::C_BLUE,   "BackToEmote"},
    {WI_CAMERA,   "相机", "拍照与录像",   watch_ui::C_CORAL,  "OpenCamera"},
    {WI_ALBUM,    "相册", "照片与录像",   0xFF8A5A,           "OpenAlbum"},
    {WI_MUSIC,    "音乐", "在线与本地",   watch_ui::C_GREEN,  "OpenMusic"},
    {WI_MUSIC,    "网易云", "我喜欢与离线", 0xE60026,          "OpenNetease"},
    {WI_ALBUM,    "文件", "查看SD卡文件", 0x39BEF7,           "OpenFiles"},
    {LV_SYMBOL_BELL, "闹钟", "日程提醒",  0xFF6B24,           "OpenAlarm"},
    {WI_TIMER,    "秒表", "毫秒计时计次", 0xF5A814,           "OpenStopwatch"},
    {WI_TIMER,    "计时器", "倒计时与番茄", 0xF7BC1E,         "OpenTimer"},
    {WI_PEN,      "便签", "语音备忘录",   0xF59E0B,           "OpenMemo"},
    {WI_CLOUD,    "天气", "彩云实时预报", watch_ui::C_CYAN,   "OpenWeather"},
    {WI_SOUND,    "木鱼", "敲敲积功德",   0xD97836,           "OpenWoodfish"},
    {WI_GAME,     "游戏盒", "6款圆屏小游戏", watch_ui::C_PURPLE, "OpenGame"},
    {WI_PEN,      "信箱", "远程涂鸦信",   0xFF4D8D,           "OpenDoodleMail"},
    {WI_SETTINGS, "设置", "主题网络蓝牙", watch_ui::C_PURPLE, "OpenSettings"},
    {WI_INFO,     "关于", "硬件电量存储", watch_ui::C_TEAL,   "OpenAbout"},
};

constexpr int kIconDiameter = 50;
constexpr int kItemW = 286;
constexpr int kMaxCapsuleInset = 36;
constexpr int kCapsuleFalloff = 136;
constexpr int kItemH = 78;
constexpr int kItemGap = 10;
constexpr int kItemCount = sizeof(kEntries) / sizeof(kEntries[0]);

ScreenLauncher *s_launcher_inst = nullptr;

lv_obj_t *create_app_icon(lv_obj_t *parent, const Entry &entry)
{
    /* Crisp solid vector icon badge (no alpha border blend overhead) */
    lv_obj_t *circle = lv_obj_create(parent);
    if (!circle) return nullptr;
    lv_obj_remove_style_all(circle);
    lv_obj_set_size(circle, kIconDiameter, kIconDiameter);
    lv_obj_set_style_radius(circle, LV_RADIUS_CIRCLE, 0);
    lv_obj_set_style_bg_color(circle, lv_color_hex(entry.tint), 0);
    lv_obj_set_style_bg_opa(circle, LV_OPA_COVER, 0);
    lv_obj_remove_flag(circle, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_remove_flag(circle, LV_OBJ_FLAG_SCROLLABLE);

    if (std::strcmp(entry.action, "OpenWoodfish") == 0) {
        /* Crisp miniature wooden fish + mallet silhouette inside the 50x50 circular badge */
        lv_obj_t *m_head = lv_obj_create(circle);
        if (!m_head) return circle;
        lv_obj_remove_style_all(m_head);
        lv_obj_set_size(m_head, 7, 7);
        lv_obj_set_pos(m_head, 23, 8);
        lv_obj_set_style_radius(m_head, LV_RADIUS_CIRCLE, 0);
        lv_obj_set_style_bg_color(m_head, lv_color_white(), 0);
        lv_obj_set_style_bg_opa(m_head, LV_OPA_COVER, 0);
        lv_obj_remove_flag(m_head, LV_OBJ_FLAG_CLICKABLE);
        lv_obj_remove_flag(m_head, LV_OBJ_FLAG_SCROLLABLE);

        lv_obj_t *m_stick = lv_obj_create(circle);
        if (!m_stick) return circle;
        lv_obj_remove_style_all(m_stick);
        lv_obj_set_size(m_stick, 13, 3);
        lv_obj_set_pos(m_stick, 28, 10);
        lv_obj_set_style_radius(m_stick, 2, 0);
        lv_obj_set_style_bg_color(m_stick, lv_color_white(), 0);
        lv_obj_set_style_bg_opa(m_stick, LV_OPA_COVER, 0);
        lv_obj_remove_flag(m_stick, LV_OBJ_FLAG_CLICKABLE);
        lv_obj_remove_flag(m_stick, LV_OBJ_FLAG_SCROLLABLE);

        lv_obj_t *wf_body = lv_obj_create(circle);
        if (!wf_body) return circle;
        lv_obj_remove_style_all(wf_body);
        lv_obj_set_size(wf_body, 30, 21);
        lv_obj_set_pos(wf_body, 10, 19);
        lv_obj_set_style_radius(wf_body, 10, 0);
        lv_obj_set_style_bg_color(wf_body, lv_color_white(), 0);
        lv_obj_set_style_bg_opa(wf_body, LV_OPA_COVER, 0);
        lv_obj_remove_flag(wf_body, LV_OBJ_FLAG_CLICKABLE);
        lv_obj_remove_flag(wf_body, LV_OBJ_FLAG_SCROLLABLE);

        lv_obj_t *wf_slit = lv_obj_create(wf_body);
        if (!wf_slit) return circle;
        lv_obj_remove_style_all(wf_slit);
        lv_obj_set_size(wf_slit, 18, 4);
        lv_obj_set_pos(wf_slit, 11, 10);
        lv_obj_set_style_radius(wf_slit, 2, 0);
        lv_obj_set_style_bg_color(wf_slit, lv_color_hex(entry.tint), 0);
        lv_obj_set_style_bg_opa(wf_slit, LV_OPA_COVER, 0);
        lv_obj_remove_flag(wf_slit, LV_OBJ_FLAG_CLICKABLE);
        lv_obj_remove_flag(wf_slit, LV_OBJ_FLAG_SCROLLABLE);

        lv_obj_t *wf_eye = lv_obj_create(wf_body);
        if (!wf_eye) return circle;
        lv_obj_remove_style_all(wf_eye);
        lv_obj_set_size(wf_eye, 7, 7);
        lv_obj_set_pos(wf_eye, 8, 8);
        lv_obj_set_style_radius(wf_eye, LV_RADIUS_CIRCLE, 0);
        lv_obj_set_style_bg_color(wf_eye, lv_color_hex(entry.tint), 0);
        lv_obj_set_style_bg_opa(wf_eye, LV_OPA_COVER, 0);
        lv_obj_remove_flag(wf_eye, LV_OBJ_FLAG_CLICKABLE);
        lv_obj_remove_flag(wf_eye, LV_OBJ_FLAG_SCROLLABLE);
    } else if (std::strcmp(entry.action, "OpenDoodleMail") == 0) {
        /* Crisp vector envelope + rose seal inside 50x50 circular badge */
        lv_obj_t *env = lv_obj_create(circle);
        if (!env) return circle;
        lv_obj_remove_style_all(env);
        lv_obj_set_size(env, 28, 20);
        lv_obj_set_pos(env, 11, 15);
        lv_obj_set_style_radius(env, 4, 0);
        lv_obj_set_style_bg_color(env, lv_color_white(), 0);
        lv_obj_set_style_bg_opa(env, LV_OPA_COVER, 0);
        lv_obj_remove_flag(env, static_cast<lv_obj_flag_t>(LV_OBJ_FLAG_CLICKABLE | LV_OBJ_FLAG_SCROLLABLE));

        lv_obj_t *flap = lv_obj_create(env);
        if (flap) {
            lv_obj_remove_style_all(flap);
            lv_obj_set_size(flap, 24, 9);
            lv_obj_set_pos(flap, 2, 2);
            lv_obj_set_style_radius(flap, 3, 0);
            lv_obj_set_style_bg_color(flap, lv_color_hex(0xFFE0EC), 0);
            lv_obj_set_style_bg_opa(flap, LV_OPA_COVER, 0);
            lv_obj_remove_flag(flap, static_cast<lv_obj_flag_t>(LV_OBJ_FLAG_CLICKABLE | LV_OBJ_FLAG_SCROLLABLE));
        }

        lv_obj_t *seal = lv_obj_create(env);
        if (seal) {
            lv_obj_remove_style_all(seal);
            lv_obj_set_size(seal, 7, 7);
            lv_obj_center(seal);
            lv_obj_set_style_radius(seal, LV_RADIUS_CIRCLE, 0);
            lv_obj_set_style_bg_color(seal, lv_color_hex(entry.tint), 0);
            lv_obj_set_style_bg_opa(seal, LV_OPA_COVER, 0);
            lv_obj_remove_flag(seal, static_cast<lv_obj_flag_t>(LV_OBJ_FLAG_CLICKABLE | LV_OBJ_FLAG_SCROLLABLE));
        }
    } else if (std::strcmp(entry.action, "OpenMemo") == 0) {
        /* Crisp vector notepad card inside 50x50 amber circle (WI_PEN missing in font_icons_28) */
        lv_obj_t *binder = lv_obj_create(circle);
        if (!binder) return circle;
        lv_obj_remove_style_all(binder);
        lv_obj_set_size(binder, 10, 3);
        lv_obj_set_pos(binder, 20, 9);
        lv_obj_set_style_radius(binder, 1, 0);
        lv_obj_set_style_bg_color(binder, lv_color_white(), 0);
        lv_obj_set_style_bg_opa(binder, LV_OPA_COVER, 0);
        lv_obj_remove_flag(binder, LV_OBJ_FLAG_CLICKABLE);
        lv_obj_remove_flag(binder, LV_OBJ_FLAG_SCROLLABLE);

        lv_obj_t *pad = lv_obj_create(circle);
        if (!pad) return circle;
        lv_obj_remove_style_all(pad);
        lv_obj_set_size(pad, 22, 26);
        lv_obj_set_pos(pad, 14, 12);
        lv_obj_set_style_radius(pad, 4, 0);
        lv_obj_set_style_bg_color(pad, lv_color_white(), 0);
        lv_obj_set_style_bg_opa(pad, LV_OPA_COVER, 0);
        lv_obj_remove_flag(pad, LV_OBJ_FLAG_CLICKABLE);
        lv_obj_remove_flag(pad, LV_OBJ_FLAG_SCROLLABLE);

        static constexpr int kLineW[3] = {12, 12, 8};
        for (int li = 0; li < 3; ++li) {
            lv_obj_t *ln = lv_obj_create(pad);
            if (!ln) return circle;
            lv_obj_remove_style_all(ln);
            lv_obj_set_size(ln, kLineW[li], 2);
            lv_obj_set_pos(ln, 5, 7 + li * 6);
            lv_obj_set_style_radius(ln, 1, 0);
            lv_obj_set_style_bg_color(ln, lv_color_hex(entry.tint), 0);
            lv_obj_set_style_bg_opa(ln, LV_OPA_COVER, 0);
            lv_obj_remove_flag(ln, LV_OBJ_FLAG_CLICKABLE);
            lv_obj_remove_flag(ln, LV_OBJ_FLAG_SCROLLABLE);
        }
    } else if (std::strcmp(entry.action, "OpenNetease") == 0) {
        /* Crisp white NetEase Cloud Music spiral-clef vector emblem inside 50x50 crimson disc */
        auto make_arc = [&](int sz, int16_t a1, int16_t a2) {
            lv_obj_t *arc = lv_arc_create(circle);
            if (!arc) return;
            lv_obj_remove_style_all(arc);
            lv_obj_set_size(arc, sz, sz);
            lv_obj_center(arc);
            lv_arc_set_bg_angles(arc, a1, a2);
            lv_arc_set_angles(arc, a1, a2);
            lv_obj_set_style_arc_width(arc, 3, LV_PART_INDICATOR);
            lv_obj_set_style_arc_color(arc, lv_color_white(), LV_PART_INDICATOR);
            lv_obj_set_style_arc_rounded(arc, true, LV_PART_INDICATOR);
            lv_obj_set_style_arc_opa(arc, LV_OPA_TRANSP, LV_PART_MAIN);
            lv_obj_set_style_bg_opa(arc, LV_OPA_TRANSP, LV_PART_KNOB);
            lv_obj_remove_flag(arc, LV_OBJ_FLAG_CLICKABLE);
            lv_obj_remove_flag(arc, LV_OBJ_FLAG_SCROLLABLE);
        };
        make_arc(34, 120, 20);
        make_arc(19, 330, 235);

        lv_obj_t *stem = lv_obj_create(circle);
        if (!stem) return circle;
        lv_obj_remove_style_all(stem);
        lv_obj_set_size(stem, 3, 17);
        lv_obj_set_pos(stem, 25, 10);
        lv_obj_set_style_radius(stem, 2, 0);
        lv_obj_set_style_bg_color(stem, lv_color_white(), 0);
        lv_obj_set_style_bg_opa(stem, LV_OPA_COVER, 0);
        lv_obj_remove_flag(stem, LV_OBJ_FLAG_CLICKABLE);
        lv_obj_remove_flag(stem, LV_OBJ_FLAG_SCROLLABLE);

        lv_obj_t *ndot = lv_obj_create(circle);
        if (!ndot) return circle;
        lv_obj_remove_style_all(ndot);
        lv_obj_set_size(ndot, 6, 6);
        lv_obj_center(ndot);
        lv_obj_set_style_radius(ndot, LV_RADIUS_CIRCLE, 0);
        lv_obj_set_style_bg_color(ndot, lv_color_white(), 0);
        lv_obj_set_style_bg_opa(ndot, LV_OPA_COVER, 0);
        lv_obj_remove_flag(ndot, LV_OBJ_FLAG_CLICKABLE);
        lv_obj_remove_flag(ndot, LV_OBJ_FLAG_SCROLLABLE);
    } else if (std::strcmp(entry.action, "OpenFiles") == 0) {
        /* Crisp vector folder silhouette inside 50x50 blue circle */
        lv_obj_t *tab = lv_obj_create(circle);
        if (!tab) return circle;
        lv_obj_remove_style_all(tab);
        lv_obj_set_size(tab, 12, 6);
        lv_obj_set_pos(tab, 10, 13);
        lv_obj_set_style_radius(tab, 2, 0);
        lv_obj_set_style_bg_color(tab, lv_color_white(), 0);
        lv_obj_set_style_bg_opa(tab, LV_OPA_COVER, 0);
        lv_obj_remove_flag(tab, LV_OBJ_FLAG_CLICKABLE);
        lv_obj_remove_flag(tab, LV_OBJ_FLAG_SCROLLABLE);

        lv_obj_t *body = lv_obj_create(circle);
        if (!body) return circle;
        lv_obj_remove_style_all(body);
        lv_obj_set_size(body, 30, 20);
        lv_obj_set_pos(body, 10, 16);
        lv_obj_set_style_radius(body, 4, 0);
        lv_obj_set_style_bg_color(body, lv_color_white(), 0);
        lv_obj_set_style_bg_opa(body, LV_OPA_COVER, 0);
        lv_obj_remove_flag(body, LV_OBJ_FLAG_CLICKABLE);
        lv_obj_remove_flag(body, LV_OBJ_FLAG_SCROLLABLE);

        lv_obj_t *crease = lv_obj_create(body);
        if (!crease) return circle;
        lv_obj_remove_style_all(crease);
        lv_obj_set_size(crease, 24, 2);
        lv_obj_set_pos(crease, 3, 5);
        lv_obj_set_style_radius(crease, 1, 0);
        lv_obj_set_style_bg_color(crease, lv_color_hex(entry.tint), 0);
        lv_obj_set_style_bg_opa(crease, LV_OPA_COVER, 0);
        lv_obj_remove_flag(crease, LV_OBJ_FLAG_CLICKABLE);
        lv_obj_remove_flag(crease, LV_OBJ_FLAG_SCROLLABLE);
    } else if (std::strcmp(entry.action, "OpenAlarm") == 0) {
        /* Classic twin-bell alarm clock silhouette inside 50x50 vivid orange-red circle */
        auto make_part = [&](int x, int y, int w, int h, int r, uint32_t c) {
            lv_obj_t *o = lv_obj_create(circle);
            if (!o) return (lv_obj_t *)nullptr;
            lv_obj_remove_style_all(o);
            lv_obj_set_size(o, w, h);
            lv_obj_set_pos(o, x, y);
            lv_obj_set_style_radius(o, r, 0);
            lv_obj_set_style_bg_color(o, lv_color_hex(c), 0);
            lv_obj_set_style_bg_opa(o, LV_OPA_COVER, 0);
            lv_obj_remove_flag(o, LV_OBJ_FLAG_CLICKABLE);
            lv_obj_remove_flag(o, LV_OBJ_FLAG_SCROLLABLE);
            return o;
        };
        /* Twin top bells */
        make_part(10, 9, 9, 8, LV_RADIUS_CIRCLE, 0xFFFFFF);
        make_part(31, 9, 9, 8, LV_RADIUS_CIRCLE, 0xFFFFFF);
        /* Tiny bottom feet */
        make_part(14, 37, 5, 5, 2, 0xFFFFFF);
        make_part(31, 37, 5, 5, 2, 0xFFFFFF);
        /* Crisp circular face ring */
        lv_obj_t *ring = lv_obj_create(circle);
        if (ring) {
            lv_obj_remove_style_all(ring);
            lv_obj_set_size(ring, 28, 28);
            lv_obj_set_pos(ring, 11, 12);
            lv_obj_set_style_radius(ring, LV_RADIUS_CIRCLE, 0);
            lv_obj_set_style_bg_color(ring, lv_color_hex(entry.tint), 0);
            lv_obj_set_style_bg_opa(ring, LV_OPA_COVER, 0);
            lv_obj_set_style_border_width(ring, 3, 0);
            lv_obj_set_style_border_color(ring, lv_color_white(), 0);
            lv_obj_set_style_border_opa(ring, LV_OPA_COVER, 0);
            lv_obj_remove_flag(ring, LV_OBJ_FLAG_CLICKABLE);
            lv_obj_remove_flag(ring, LV_OBJ_FLAG_SCROLLABLE);
        }
        /* Clock hands: 12 o'clock & 3 o'clock */
        make_part(24, 18, 3, 9, 1, 0xFFFFFF);
        make_part(24, 24, 8, 3, 1, 0xFFFFFF);
    } else if (std::strcmp(entry.action, "OpenStopwatch") == 0) {
        /* Crisp stopwatch silhouette inside 50x50 amber-gold circle */
        auto make_part = [&](int x, int y, int w, int h, int r) {
            lv_obj_t *o = lv_obj_create(circle);
            if (!o) return;
            lv_obj_remove_style_all(o);
            lv_obj_set_size(o, w, h);
            lv_obj_set_pos(o, x, y);
            lv_obj_set_style_radius(o, r, 0);
            lv_obj_set_style_bg_color(o, lv_color_white(), 0);
            lv_obj_set_style_bg_opa(o, LV_OPA_COVER, 0);
            lv_obj_remove_flag(o, LV_OBJ_FLAG_CLICKABLE);
            lv_obj_remove_flag(o, LV_OBJ_FLAG_SCROLLABLE);
        };
        /* Top pusher crown + neck + side start button */
        make_part(20, 8, 10, 3, 1);
        make_part(23, 11, 4, 4, 1);
        make_part(34, 13, 4, 4, 2);
        /* Circular watch ring */
        lv_obj_t *ring = lv_obj_create(circle);
        if (ring) {
            lv_obj_remove_style_all(ring);
            lv_obj_set_size(ring, 26, 26);
            lv_obj_set_pos(ring, 12, 14);
            lv_obj_set_style_radius(ring, LV_RADIUS_CIRCLE, 0);
            lv_obj_set_style_bg_opa(ring, LV_OPA_TRANSP, 0);
            lv_obj_set_style_border_width(ring, 3, 0);
            lv_obj_set_style_border_color(ring, lv_color_white(), 0);
            lv_obj_set_style_border_opa(ring, LV_OPA_COVER, 0);
            lv_obj_remove_flag(ring, LV_OBJ_FLAG_CLICKABLE);
            lv_obj_remove_flag(ring, LV_OBJ_FLAG_SCROLLABLE);
        }
        /* Diagonal stopwatch hand + center pivot */
        static constexpr lv_point_precise_t kSwHand[2] = {{25, 27}, {31, 21}};
        lv_obj_t *hand = lv_line_create(circle);
        if (hand) {
            lv_obj_remove_style_all(hand);
            lv_line_set_points(hand, kSwHand, 2);
            lv_obj_set_style_line_width(hand, 3, 0);
            lv_obj_set_style_line_color(hand, lv_color_white(), 0);
            lv_obj_set_style_line_rounded(hand, true, 0);
            lv_obj_remove_flag(hand, LV_OBJ_FLAG_CLICKABLE);
            lv_obj_remove_flag(hand, LV_OBJ_FLAG_SCROLLABLE);
        }
        make_part(23, 25, 4, 4, LV_RADIUS_CIRCLE);
    } else if (std::strcmp(entry.action, "OpenTimer") == 0) {
        /* Crisp hourglass silhouette inside 50x50 warm gold circle */
        auto make_bar = [&](int x, int y, int w, int h, int r) {
            lv_obj_t *o = lv_obj_create(circle);
            if (!o) return;
            lv_obj_remove_style_all(o);
            lv_obj_set_size(o, w, h);
            lv_obj_set_pos(o, x, y);
            lv_obj_set_style_radius(o, r, 0);
            lv_obj_set_style_bg_color(o, lv_color_white(), 0);
            lv_obj_set_style_bg_opa(o, LV_OPA_COVER, 0);
            lv_obj_remove_flag(o, LV_OBJ_FLAG_CLICKABLE);
            lv_obj_remove_flag(o, LV_OBJ_FLAG_SCROLLABLE);
        };
        /* Top & bottom hourglass caps */
        make_bar(15, 10, 20, 3, 1);
        make_bar(15, 37, 20, 3, 1);
        /* Crisp anti-aliased hourglass walls */
        static constexpr lv_point_precise_t kHgLeft[3] = {{17, 13}, {25, 25}, {17, 37}};
        static constexpr lv_point_precise_t kHgRight[3] = {{33, 13}, {25, 25}, {33, 37}};
        for (const auto *pts : {kHgLeft, kHgRight}) {
            lv_obj_t *wall = lv_line_create(circle);
            if (!wall) continue;
            lv_obj_remove_style_all(wall);
            lv_line_set_points(wall, pts, 3);
            lv_obj_set_style_line_width(wall, 3, 0);
            lv_obj_set_style_line_color(wall, lv_color_white(), 0);
            lv_obj_set_style_line_rounded(wall, true, 0);
            lv_obj_remove_flag(wall, LV_OBJ_FLAG_CLICKABLE);
            lv_obj_remove_flag(wall, LV_OBJ_FLAG_SCROLLABLE);
        }
        /* Lower chamber sand pile */
        make_bar(23, 28, 4, 2, 1);
        make_bar(21, 30, 8, 3, 1);
        make_bar(19, 33, 12, 4, 1);
    } else {
        lv_obj_t *glyph = lv_label_create(circle);
        if (!glyph) return circle;
        lv_label_set_text(glyph, entry.icon);
        lv_obj_set_style_text_font(glyph, &font_icons_28, 0);
        lv_obj_set_style_text_color(glyph, lv_color_white(), 0);
        lv_obj_center(glyph);
    }
    return circle;
}

constexpr int capsule_inset(int center_distance)
{
    const int dist = std::min(center_distance, kCapsuleFalloff);
    const int inset = kMaxCapsuleInset * dist * dist / (kCapsuleFalloff * kCapsuleFalloff);
    return (inset + 2) & ~3;
}

static_assert(capsule_inset(0) == 0 && capsule_inset(kCapsuleFalloff) == kMaxCapsuleInset);

int16_t s_last_inset[kItemCount];

void reset_capsule_cache()
{
    for (int i = 0; i < kItemCount; ++i) {
        s_last_inset[i] = -1000;
    }
}

void update_capsule_widths(lv_obj_t *list)
{
    lv_area_t viewport;
    lv_obj_get_coords(list, &viewport);
    const int32_t center_y = round_ui::kScreenSize / 2;
    const auto count = lv_obj_get_child_count(list);
    for (uint32_t i = 0; i < count; ++i) {
        auto *slot = lv_obj_get_child(list, static_cast<int32_t>(i));
        if (!slot) continue;
        lv_area_t area;
        lv_obj_get_coords(slot, &area);
        if (area.y2 < viewport.y1 - kItemH || area.y1 > viewport.y2 + kItemH) {
            continue;
        }
        auto *item = lv_obj_get_child(slot, 0);
        if (!item) continue;
        const int16_t inset = static_cast<int16_t>(
            capsule_inset(std::abs((area.y1 + area.y2) / 2 - center_y)));
        if (i < static_cast<uint32_t>(kItemCount)) {
            if (s_last_inset[i] != inset) {
                s_last_inset[i] = inset;
                lv_obj_set_style_transform_width(item, -inset, LV_PART_MAIN);
            }
        } else if (lv_obj_get_style_transform_width(item, LV_PART_MAIN) != -inset) {
            lv_obj_set_style_transform_width(item, -inset, LV_PART_MAIN);
        }
    }
}

int32_t s_focused_index = -1;

void update_focused_item(lv_obj_t *list)
{
    const int32_t center_y = round_ui::kScreenSize / 2;

    int32_t focused_index = -1;
    int32_t best_dist = 60;
    const auto count = lv_obj_get_child_count(list);
    for (uint32_t i = 0; i < count; ++i) {
        lv_area_t area;
        lv_obj_get_coords(lv_obj_get_child(list, static_cast<int32_t>(i)), &area);
        const int32_t dist = std::abs((area.y1 + area.y2) / 2 - center_y);
        if (dist < best_dist) {
            best_dist = dist;
            focused_index = static_cast<int32_t>(i);
        }
    }
    if (focused_index == s_focused_index) {
        return;
    }
    auto update_color = [list](int32_t index, uint32_t color) {
        if (index >= 0) {
            auto *slot = lv_obj_get_child(list, index);
            auto *item = slot ? lv_obj_get_child(slot, 0) : nullptr;
            if (item) {
                lv_obj_set_style_bg_color(item, lv_color_hex(color), 0);
            }
        }
    };
    const auto &t = watch_ui::theme();
    const int32_t prev = s_focused_index;
    update_color(prev, t.surface);
    update_color(focused_index, t.surface_hi);
    s_focused_index = focused_index;
    if (s_launcher_inst != nullptr) {
        s_launcher_inst->sync_focused_icon_sprites(prev, focused_index);
    }
}

}  // namespace

ScreenLauncher::ScreenLauncher()
    : StateBase(BROOKESIA_DESCRIBE_TO_STR(DisplayScreen::Launcher))
{
    BROOKESIA_LOG_TRACE_GUARD_WITH_THIS();
    s_launcher_inst = this;

    init_screen_ = lv_screen_active();
    BROOKESIA_CHECK_NULL_EXIT(init_screen_, "Failed to get active screen");

    build_ui();
    theme_listener_ = watch_ui::add_theme_listener([this]() {
        apply_theme_styles();
        compositor_.mark_dirty();
    });
}

ScreenLauncher::~ScreenLauncher()
{
    BROOKESIA_LOG_TRACE_GUARD_WITH_THIS();
    if (s_launcher_inst == this) {
        s_launcher_inst = nullptr;
    }
    watch_ui::remove_theme_listener(theme_listener_);
    theme_listener_ = 0;
    if (clock_timer_ != nullptr) {
        lv_timer_delete(clock_timer_);
        clock_timer_ = nullptr;
    }
    destroy_ui();
}

void ScreenLauncher::show_frozen_emote(bool show)
{
    if (bg_emote_img_ == nullptr) {
        return;
    }
    if (!show) {
        lv_obj_add_flag(bg_emote_img_, LV_OBJ_FLAG_HIDDEN);
        return;
    }
    const uint8_t *data = nullptr;
    uint32_t w = 0;
    uint32_t h = 0;
    if (!brookesia_emote_get_frozen_frame(&data, &w, &h) || data == nullptr || w == 0 || h == 0) {
        lv_obj_add_flag(bg_emote_img_, LV_OBJ_FLAG_HIDDEN);
        return;
    }
    bg_emote_dsc_.header.magic = LV_IMAGE_HEADER_MAGIC;
    bg_emote_dsc_.header.cf = LV_COLOR_FORMAT_RGB565;
    bg_emote_dsc_.header.w = w;
    bg_emote_dsc_.header.h = h;
    bg_emote_dsc_.header.stride = w * 2;
    bg_emote_dsc_.data_size = w * h * 2;
    bg_emote_dsc_.data = data;
    lv_image_set_src(bg_emote_img_, &bg_emote_dsc_);
    lv_obj_remove_flag(bg_emote_img_, LV_OBJ_FLAG_HIDDEN);
    lv_obj_invalidate(bg_emote_img_);
}

void ScreenLauncher::set_drag_offset(int offset)
{
    if (panel_ == nullptr) {
        return;
    }
    const int clamped = std::clamp(offset, 0, round_ui::kScreenSize);
    if (clamped != 0 && menu_ && !compositor_.is_compositing()) {
        lv_obj_stop_scroll_anim(menu_);
    }
    compositor_.set_offset(clamped);
}

void ScreenLauncher::settle_drag(bool commit, bool dismissing)
{
    auto &display = Display::get_instance();
    if (panel_ == nullptr || !is_active_.load(std::memory_order_acquire)) {
        display.follow_settling_ = false;
        return;
    }
    lv_anim_delete(panel_, nullptr);
    const int from = compositor_.offset();
    const bool go_emote = dismissing ? commit : !commit;
    const int to = go_emote ? round_ui::kScreenSize : 0;
    const int distance = std::abs(to - from);
    const uint32_t duration = std::clamp(85 + distance / 4, 85, 175);
    display.begin_transition_sample(true, go_emote);

    lv_anim_t anim;
    lv_anim_init(&anim);
    lv_anim_set_var(&anim, panel_);
    lv_anim_set_user_data(&anim, this);
    lv_anim_set_values(&anim, from, to);
    lv_anim_set_time(&anim, duration);
    lv_anim_set_path_cb(&anim, lv_anim_path_ease_out);
    lv_anim_set_custom_exec_cb(&anim, [](lv_anim_t *a, int32_t value) {
        auto *self = static_cast<ScreenLauncher *>(lv_anim_get_user_data(a));
        self->compositor_.set_offset(value);
    });
    const auto complete = [](lv_anim_t *a) {
        auto *self = static_cast<ScreenLauncher *>(lv_anim_get_user_data(a));
        auto &display = Display::get_instance();
        if (!self || !self->panel_ || !self->is_active_.load(std::memory_order_acquire)) {
            display.follow_settling_ = false;
            return;
        }
        const bool exiting = self->compositor_.offset() >= round_ui::kScreenSize / 2;
        display.end_transition_sample(true, exiting);
        if (exiting) {
            self->compositor_.finish_drag(false);
            if (display.trigger_ui_action(BROOKESIA_DESCRIBE_TO_STR(DisplayAction::BackToEmote))) {
                return;
            }
        }
        self->compositor_.finish_drag(true);
        display.follow_settling_ = false;
        if (self->compositor_.consume_dirty()) {
            self->refresh_header(false);
        }
    };
    lv_anim_set_completed_cb(&anim, complete);
    if (distance <= 2 || lv_anim_start(&anim) == nullptr) {
        compositor_.set_offset(to);
        complete(&anim);
    }
}

void ScreenLauncher::build_ui()
{
    root_ = lv_obj_create(nullptr);
    lv_obj_remove_style_all(root_);
    lv_obj_set_size(root_, round_ui::kScreenSize, round_ui::kScreenSize);
    lv_obj_set_style_bg_color(root_, lv_color_hex(watch_ui::C_BG), 0);
    lv_obj_set_style_bg_opa(root_, LV_OPA_COVER, 0);
    lv_obj_remove_flag(root_, LV_OBJ_FLAG_SCROLLABLE);

    /* Frozen Emote backdrop (child 0, shown ONLY during left/right slide transition;
       hidden once settled at x=0 so vertical list scrolling incurs zero extra overdraw!) */
    bg_emote_img_ = lv_image_create(root_);
    lv_obj_set_pos(bg_emote_img_, 0, 0);
    lv_obj_set_size(bg_emote_img_, round_ui::kScreenSize, round_ui::kScreenSize);
    lv_obj_remove_flag(bg_emote_img_, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_add_flag(bg_emote_img_, LV_OBJ_FLAG_HIDDEN);

    /* High-layer cover container (same architecture as ScreenControlCenter so LVGL
       translate_x works smoothly 1:1 with the finger — root screens ignore translate_x!). */
    panel_ = lv_obj_create(root_);
    lv_obj_remove_style_all(panel_);
    lv_obj_set_size(panel_, round_ui::kScreenSize, round_ui::kScreenSize);
    lv_obj_set_style_bg_color(panel_, lv_color_hex(watch_ui::C_BG), 0);
    lv_obj_set_style_bg_opa(panel_, LV_OPA_COVER, 0);
    lv_obj_remove_flag(panel_, LV_OBJ_FLAG_SCROLLABLE);


    /* Subtle top watch header */
    lv_obj_t *top_bar = lv_obj_create(panel_);
    lv_obj_remove_style_all(top_bar);
    lv_obj_set_size(top_bar, LV_SIZE_CONTENT, LV_SIZE_CONTENT);
    lv_obj_set_flex_flow(top_bar, LV_FLEX_FLOW_ROW);
    lv_obj_set_flex_align(top_bar, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    lv_obj_set_style_pad_column(top_bar, 10, 0);
    lv_obj_set_style_pad_hor(top_bar, 12, 0);
    lv_obj_set_style_pad_ver(top_bar, 2, 0);
    lv_obj_set_style_bg_color(top_bar, lv_color_hex(watch_ui::C_BG), 0);
    lv_obj_set_style_bg_opa(top_bar, LV_OPA_COVER, 0);
    lv_obj_set_style_radius(top_bar, LV_RADIUS_CIRCLE, 0);
    lv_obj_align(top_bar, LV_ALIGN_TOP_MID, 0, 18);
    top_bar_ = top_bar;

    time_label_ = lv_label_create(top_bar);
    lv_obj_set_style_text_font(time_label_, &font_ui_14, 0);
    lv_obj_set_style_text_color(time_label_, lv_color_hex(watch_ui::C_TEXT), 0);
    lv_obj_set_width(time_label_, 62);
    lv_label_set_long_mode(time_label_, LV_LABEL_LONG_SCROLL_CIRCULAR);
    lv_label_set_text(time_label_, watch_clock::offline_status_label());

    /* Status icons only - the SSID text made the header noisy and cost an extra RPC.
       Each glyph lives in a fixed 16x16 box and is centred inside it, otherwise the two symbol
       glyphs (different ascent) sit on different baselines. */
    auto create_status_icon = [&](const char *symbol) {
        lv_obj_t *box = lv_obj_create(top_bar);
        lv_obj_remove_style_all(box);
        lv_obj_set_size(box, 16, 16);
        lv_obj_remove_flag(box, LV_OBJ_FLAG_SCROLLABLE);

        lv_obj_t *icon = lv_label_create(box);
        lv_obj_set_style_text_font(icon, &font_icons, 0);
        lv_obj_set_style_text_color(icon, lv_color_hex(watch_ui::C_SUB), 0);
        lv_label_set_text(icon, symbol);
        lv_obj_center(icon);
        return icon;
    };

    wifi_icon_ = create_status_icon(WI_WIFI);
    bt_icon_ = create_status_icon(WI_BT);

    /* Minimalist horizontal battery icon (gray when discharging, green when charging, no text). */
    lv_obj_t *batt_wrap = lv_obj_create(top_bar);
    lv_obj_remove_style_all(batt_wrap);
    lv_obj_set_size(batt_wrap, 27, 13);
    lv_obj_remove_flag(batt_wrap, LV_OBJ_FLAG_SCROLLABLE);

    batt_body_ = lv_obj_create(batt_wrap);
    lv_obj_remove_style_all(batt_body_);
    lv_obj_set_size(batt_body_, 24, 12);
    lv_obj_set_pos(batt_body_, 0, 0);
    lv_obj_set_style_bg_opa(batt_body_, LV_OPA_TRANSP, 0);
    lv_obj_set_style_border_width(batt_body_, 1, 0);
    lv_obj_set_style_border_color(batt_body_, lv_color_hex(0x8E8E93), 0);
    lv_obj_set_style_radius(batt_body_, 3, 0);
    lv_obj_remove_flag(batt_body_, LV_OBJ_FLAG_SCROLLABLE);

    batt_fill_ = lv_obj_create(batt_body_);
    lv_obj_remove_style_all(batt_fill_);
    lv_obj_set_size(batt_fill_, 18, 8);
    lv_obj_set_pos(batt_fill_, 2, 1);
    lv_obj_set_style_bg_color(batt_fill_, lv_color_hex(0x8E8E93), 0);
    lv_obj_set_style_bg_opa(batt_fill_, LV_OPA_COVER, 0);
    lv_obj_set_style_radius(batt_fill_, 1, 0);
    lv_obj_remove_flag(batt_fill_, LV_OBJ_FLAG_SCROLLABLE);

    batt_nub_ = lv_obj_create(batt_wrap);
    lv_obj_remove_style_all(batt_nub_);
    lv_obj_set_size(batt_nub_, 2, 6);
    lv_obj_set_pos(batt_nub_, 25, 3);
    lv_obj_set_style_bg_color(batt_nub_, lv_color_hex(0x8E8E93), 0);
    lv_obj_set_style_bg_opa(batt_nub_, LV_OPA_COVER, 0);
    lv_obj_set_style_radius(batt_nub_, 1, 0);
    lv_obj_remove_flag(batt_nub_, LV_OBJ_FLAG_SCROLLABLE);

    /* Classic curved vertical capsule list (covers y = 48..360 so bottom thumb swipes never hit a dead zone) */
    lv_obj_t *list = lv_obj_create(panel_);
    lv_obj_remove_style_all(list);
    constexpr int column = 288; // leave one pixel either side of the widest capsule
    watch_ui::set_scroll_column(list, round_ui::kScreenSize, column, round_ui::kScreenSize - 48);
    lv_obj_align(list, LV_ALIGN_TOP_MID, 0, 48);
    lv_obj_set_style_bg_opa(list, LV_OPA_TRANSP, 0);
    lv_obj_set_style_pad_top(list, 24, 0);
    lv_obj_set_style_pad_bottom(list, 188, 0);
    lv_obj_add_flag(list, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_scroll_dir(list, LV_DIR_VER);
    lv_obj_set_scrollbar_mode(list, LV_SCROLLBAR_MODE_OFF);
    /* Pure 1:1 free inertial scroll — NO LV_SCROLL_SNAP_CENTER (which caused holding/pressing
       an item to violently jump/auto-scroll the list up or down). */
    lv_obj_set_scroll_snap_y(list, LV_SCROLL_SNAP_NONE);
    menu_ = list;

    s_focused_index = -1;
    reset_capsule_cache();
    build_icon_sprites();
    for (int i = 0; i < kItemCount; ++i) {
        const auto &entry = kEntries[i];

        // The slot fixes the scroll extent. Only the capsule's drawn outline changes.
        lv_obj_t *slot = lv_obj_create(list);
        if (!slot) break;
        lv_obj_remove_style_all(slot);
        lv_obj_set_size(slot, kItemW, kItemH);
        lv_obj_set_pos(slot, (column - kItemW) / 2, i * (kItemH + kItemGap));
        lv_obj_remove_flag(slot, LV_OBJ_FLAG_SCROLLABLE);
        lv_obj_remove_flag(slot, LV_OBJ_FLAG_CLICKABLE);
        lv_obj_add_flag(slot, LV_OBJ_FLAG_SCROLL_CHAIN);

        lv_obj_t *item = lv_obj_create(slot);
        if (!item) {
            lv_obj_delete(slot);
            break;
        }
        watch_ui::style_card(item, watch_ui::C_SURFACE, kItemH / 2, 0);
        lv_obj_set_style_bg_color(item, lv_color_hex(watch_ui::C_SURFACE_PRESS), LV_STATE_PRESSED);
        lv_obj_set_size(item, kItemW, kItemH);
        lv_obj_set_pos(item, 0, 0);
        lv_obj_add_flag(item, LV_OBJ_FLAG_CLICKABLE);
        lv_obj_add_flag(item, LV_OBJ_FLAG_SCROLL_CHAIN);
        /* CRITICAL: never enable SCROLL_ON_FOCUS — holding a finger on a card would focus it
           and make LVGL auto-scroll the list even when the finger is completely still! */
        lv_obj_remove_flag(item, LV_OBJ_FLAG_SCROLL_ON_FOCUS);

        lv_obj_t *circle = nullptr;
        if (icon_sprites_ready_ && icon_sprites_[i].data != nullptr) {
            circle = lv_image_create(item);
            if (circle) {
                lv_image_set_src(circle, &icon_sprites_[i]);
                lv_obj_set_size(circle, kIconDiameter, kIconDiameter);
                lv_obj_remove_flag(circle, LV_OBJ_FLAG_CLICKABLE);
                lv_obj_remove_flag(circle, LV_OBJ_FLAG_SCROLLABLE);
            }
        } else {
            circle = create_app_icon(item, entry);
        }
        if (!circle) {
            lv_obj_delete(slot);
            break;
        }
        lv_obj_align(circle, LV_ALIGN_LEFT_MID, 14 + kMaxCapsuleInset, 0);

        lv_obj_t *title = lv_label_create(item);
        if (!title) {
            lv_obj_delete(slot);
            break;
        }
        lv_label_set_text(title, entry.title);
        lv_obj_set_style_text_font(title, &font_ui_20, 0);
        lv_obj_set_style_text_color(title, lv_color_hex(watch_ui::C_TEXT), 0);
        lv_obj_align(title, LV_ALIGN_LEFT_MID, 76 + kMaxCapsuleInset, -11);

        lv_obj_t *sub = lv_label_create(item);
        if (!sub) {
            lv_obj_delete(slot);
            break;
        }
        lv_label_set_text(sub, entry.subtitle);
        lv_obj_set_style_text_font(sub, &font_ui_14, 0);
        lv_obj_set_style_text_color(sub, lv_color_hex(watch_ui::C_SUB), 0);
        lv_obj_align(sub, LV_ALIGN_LEFT_MID, 76 + kMaxCapsuleInset, 12);

        lv_obj_t *chev = lv_label_create(item);
        if (!chev) {
            lv_obj_delete(slot);
            break;
        }
        lv_label_set_text(chev, WI_CHEV_R);
        lv_obj_set_style_text_font(chev, &font_icons, 0);
        lv_obj_set_style_text_color(chev, lv_color_hex(watch_ui::C_SUB), 0);
        lv_obj_set_pos(chev, kItemW - 34 - kMaxCapsuleInset, (kItemH - 20) / 2);

        lv_obj_add_event_cb(item, [](lv_event_t *event) {
            if (s_launcher_inst != nullptr) {
                s_launcher_inst->sync_icon_sprite(
                    static_cast<int32_t>(reinterpret_cast<uintptr_t>(lv_event_get_user_data(event))));
            }
        }, LV_EVENT_STATE_CHANGED, reinterpret_cast<void *>(static_cast<uintptr_t>(i)));

        lv_obj_add_event_cb(item, [](lv_event_t *event) {
            if (!Display::get_instance().is_click_allowed()) {
                return;
            }
            if (auto *input = lv_event_get_indev(event)) {
                auto *capsule = static_cast<lv_obj_t *>(lv_event_get_current_target(event));
                lv_point_t point;
                lv_indev_get_point(input, &point);
                lv_area_t bounds;
                lv_obj_get_coords(capsule, &bounds);
                const int expansion = lv_obj_get_style_transform_width(capsule, LV_PART_MAIN);
                if (point.x < bounds.x1 - expansion || point.x > bounds.x2 + expansion) {
                    return;
                }
            }
            const auto *action = static_cast<const char *>(lv_event_get_user_data(event));
            if (action == nullptr || action[0] == '\0') {
                return;
            }
            auto *capsule = static_cast<lv_obj_t *>(lv_event_get_current_target(event));
            auto &display = Display::get_instance();
            display.screen_launcher_->open_from_icon(action, lv_obj_get_child(capsule, 0));
        }, LV_EVENT_SHORT_CLICKED, const_cast<char *>(entry.action));
    }

    /* The strip must stay above the capsules: a scrolled item used to slide over the clock
       and the status icons (only visible when entering with a non-zero scroll offset). */
    if (top_bar_ != nullptr) {
        lv_obj_move_foreground(top_bar_);
    }

    lv_obj_update_layout(list);
    if (lv_obj_get_child_count(list) > 0) {
        lv_obj_scroll_to_view(lv_obj_get_child(list, 0), LV_ANIM_OFF);
    }
    update_capsule_widths(list);
    update_focused_item(list);

    lv_obj_add_event_cb(list, [](lv_event_t *event) {
        Display::get_instance().notify_scroll_activity();
        update_capsule_widths(static_cast<lv_obj_t *>(lv_event_get_current_target(event)));
    }, LV_EVENT_SCROLL, nullptr);

    lv_obj_add_event_cb(list, [](lv_event_t *event) {
        Display::get_instance().notify_scroll_activity();
        lv_obj_t *target = static_cast<lv_obj_t *>(lv_event_get_current_target(event));
        update_focused_item(target);
    }, LV_EVENT_SCROLL_END, nullptr);

    apply_theme_styles();
    compositor_.attach(root_, panel_, bg_emote_img_, watch_ui::DragAxis::Horizontal);
}

void ScreenLauncher::apply_theme_styles()
{
    if (!panel_) return;
    applied_theme_ = static_cast<uint32_t>(watch_ui::current_theme_id());
    if (icon_sprites_theme_ != applied_theme_) {
        build_icon_sprites(true);
    }
    const auto &t = watch_ui::theme();
    watch_ui::apply_screen_bg(panel_);
    if (top_bar_) {
        lv_obj_set_style_bg_color(top_bar_, watch_ui::lv_col(t.bg), 0);
    }
    if (time_label_) {
        lv_obj_set_style_text_color(time_label_, watch_ui::lv_col(t.text), 0);
    }
    if (menu_) {
        const uint32_t count = lv_obj_get_child_count(menu_);
        for (uint32_t i = 0; i < count; ++i) {
            lv_obj_t *slot = lv_obj_get_child(menu_, static_cast<int32_t>(i));
            if (!slot || lv_obj_get_child_count(slot) == 0) continue;
            lv_obj_t *item = lv_obj_get_child(slot, 0);
            const bool focused = (static_cast<int32_t>(i) == s_focused_index);
            lv_obj_set_style_bg_color(item, watch_ui::lv_col(focused ? t.surface_hi : t.surface), 0);
            lv_obj_set_style_bg_color(item, watch_ui::lv_col(t.surface_press), LV_STATE_PRESSED);
            lv_obj_set_style_border_width(item, t.card_border_w, 0);
            if (t.card_border_w > 0) {
                lv_obj_set_style_border_color(item, watch_ui::lv_col(t.card_border_col), 0);
            }
            if (icon_sprites_ready_ && i < static_cast<uint32_t>(kItemCount)) {
                sync_icon_sprite(static_cast<int32_t>(i));
            }
            if (lv_obj_get_child_count(item) >= 4) {
                lv_obj_set_style_text_color(lv_obj_get_child(item, 1), watch_ui::lv_col(t.text), 0);
                lv_obj_set_style_text_color(lv_obj_get_child(item, 2), watch_ui::lv_col(t.text_sub), 0);
                lv_obj_set_style_text_color(lv_obj_get_child(item, 3), watch_ui::lv_col(t.text_sub), 0);
            }
        }
    }
}

void ScreenLauncher::sync_icon_sprite(int32_t idx)
{
    if (!icon_sprites_ready_ || !menu_ || idx < 0 || idx >= kItemCount) return;
    auto *slot = lv_obj_get_child(menu_, idx);
    auto *item = slot ? lv_obj_get_child(slot, 0) : nullptr;
    auto *ico = item ? lv_obj_get_child(item, 0) : nullptr;
    if (!ico) return;
    const bool pressed = lv_obj_has_state(item, LV_STATE_PRESSED);
    const bool focused = (idx == s_focused_index);
    lv_image_set_src(ico, pressed ? &icon_sprites_press_[idx]
                                  : (focused ? &icon_sprites_hi_[idx] : &icon_sprites_[idx]));
}

void ScreenLauncher::sync_focused_icon_sprites(int32_t prev_idx, int32_t next_idx)
{
    sync_icon_sprite(prev_idx);
    sync_icon_sprite(next_idx);
}

void ScreenLauncher::build_icon_sprites(bool force_rebuild)
{
    static_assert(kItemCount == 16, "Update icon_sprites_ array size in launcher.hpp");
    const uint32_t cur_theme = static_cast<uint32_t>(watch_ui::current_theme_id());
    if (icon_sprites_ready_ && !force_rebuild && icon_sprites_theme_ == cur_theme) return;

    const uint32_t stride = lv_draw_buf_width_to_stride(kIconDiameter, LV_COLOR_FORMAT_RGB565);
    const size_t raw_bytes = static_cast<size_t>(stride) * kIconDiameter;
    const size_t slot_bytes = (raw_bytes + 63u) & ~size_t(63u);
    const size_t total_bytes = slot_bytes * kItemCount * 3u;

    uint8_t *slab = icon_sprite_slab_;
    if (!slab) {
        slab = static_cast<uint8_t *>(
            heap_caps_aligned_alloc(64, total_bytes, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
        if (!slab) {
            ESP_LOGW("Launcher", "PSRAM RGB565 icon sprite alloc failed (%u B), using vector icons",
                     static_cast<unsigned>(total_bytes));
            return;
        }
    }

    lv_obj_t *stage = lv_obj_create(nullptr);
    if (!stage) {
        if (!icon_sprite_slab_) heap_caps_free(slab);
        return;
    }
    lv_obj_t *tile = lv_obj_create(stage);
    if (!tile) {
        lv_obj_delete(stage);
        if (!icon_sprite_slab_) heap_caps_free(slab);
        return;
    }
    lv_obj_remove_style_all(tile);
    lv_obj_set_size(tile, kIconDiameter, kIconDiameter);
    lv_obj_set_pos(tile, 0, 0);
    lv_obj_set_style_bg_opa(tile, LV_OPA_COVER, 0);
    lv_obj_remove_flag(tile, LV_OBJ_FLAG_SCROLLABLE);

    const auto &t = watch_ui::theme();
    const uint32_t bg_colors[3] = {t.surface, t.surface_hi, t.surface_press};
    bool ok_all = true;
    for (int i = 0; i < kItemCount && ok_all; ++i) {
        lv_obj_t *icon = create_app_icon(tile, kEntries[i]);
        if (!icon) {
            ok_all = false;
            break;
        }
        lv_obj_set_pos(icon, 0, 0);
        for (int variant = 0; variant < 3; ++variant) {
            lv_draw_buf_t &dst = (variant == 0) ? icon_sprites_[i]
                                                : ((variant == 1) ? icon_sprites_hi_[i] : icon_sprites_press_[i]);
            if (dst.data) lv_image_cache_drop(&dst);
            uint8_t *pixels = slab + static_cast<size_t>(variant * kItemCount + i) * slot_bytes;
            if (lv_draw_buf_init(&dst, kIconDiameter, kIconDiameter, LV_COLOR_FORMAT_RGB565,
                                 stride, pixels, raw_bytes) != LV_RESULT_OK) {
                ok_all = false;
                break;
            }
            lv_obj_set_style_bg_color(tile, watch_ui::lv_col(bg_colors[variant]), 0);
            lv_obj_update_layout(tile);
            if (lv_snapshot_take_to_draw_buf(tile, LV_COLOR_FORMAT_RGB565, &dst) != LV_RESULT_OK) {
                ok_all = false;
                break;
            }
        }
        lv_obj_delete(icon);
    }
    lv_obj_delete(stage);

    if (!ok_all) {
        for (int i = 0; i < kItemCount; ++i) {
            if (icon_sprites_[i].data) lv_image_cache_drop(&icon_sprites_[i]);
            if (icon_sprites_hi_[i].data) lv_image_cache_drop(&icon_sprites_hi_[i]);
            if (icon_sprites_press_[i].data) lv_image_cache_drop(&icon_sprites_press_[i]);
            icon_sprites_[i] = {};
            icon_sprites_hi_[i] = {};
            icon_sprites_press_[i] = {};
        }
        if (!icon_sprite_slab_) heap_caps_free(slab);
        ESP_LOGW("Launcher", "RGB565 icon sprite snapshot failed, using vector icons");
        return;
    }

    icon_sprite_slab_ = slab;
    icon_sprites_theme_ = cur_theme;
    icon_sprites_ready_ = true;
    ESP_LOGI("Launcher", "Pre-rendered %dx3 opaque RGB565 icon sprites in PSRAM (%u KB, 0 B SRAM)",
             kItemCount, static_cast<unsigned>(total_bytes / 1024u));
}

void ScreenLauncher::free_icon_sprites()
{
    for (int i = 0; i < kItemCount; ++i) {
        if (icon_sprites_[i].data) lv_image_cache_drop(&icon_sprites_[i]);
        if (icon_sprites_hi_[i].data) lv_image_cache_drop(&icon_sprites_hi_[i]);
        if (icon_sprites_press_[i].data) lv_image_cache_drop(&icon_sprites_press_[i]);
        icon_sprites_[i] = {};
        icon_sprites_hi_[i] = {};
        icon_sprites_press_[i] = {};
    }
    if (icon_sprite_slab_) {
        heap_caps_free(icon_sprite_slab_);
        icon_sprite_slab_ = nullptr;
    }
    icon_sprites_theme_ = 0xFFFFFFFFu;
    icon_sprites_ready_ = false;
}

void ScreenLauncher::destroy_ui()
{
    clear_app_motion();
    clear_app_frame();
    heap_caps_free(app_frame_);
    app_frame_ = nullptr;
    applied_theme_ = 0xFFFFFFFFu;
    reset_capsule_cache();
    compositor_.detach();
    if (root_) {
        lv_obj_delete(root_);
        root_ = nullptr;
    }
    free_icon_sprites();
    bg_emote_img_ = nullptr;
    panel_ = nullptr;
    menu_ = nullptr;
    time_label_ = nullptr;
    wifi_icon_ = nullptr;
    bt_icon_ = nullptr;
    batt_body_ = batt_fill_ = batt_nub_ = nullptr;
}

void ScreenLauncher::open_from_icon(const char *action, lv_obj_t *icon)
{
    auto &display = Display::get_instance();
    if (app_motion_ || watch_intercom::foreground_call() || watch_intercom::monitor_page_visible()) return;
    launch_action_.clear();
    launched_state_.clear();
    if (icon) {
        lv_area_t area;
        lv_obj_get_coords(icon, &area);
        icon_origin_ = {(area.x1 + area.x2 + 1) / 2, (area.y1 + area.y2 + 1) / 2};
        source_icon_ = icon;
        launch_action_ = action;
        ESP_LOGI("LauncherMotion", "Opening %s", action);
        start_app_motion(true);
        return;
    }
    display.trigger_ui_action(action);
}

void ScreenLauncher::clear_app_frame()
{
    capture_app_frame_ = false;
    app_frame_stale_ = false;
    app_frame_last_capture_us_ = 0;
    app_frame_screen_ = nullptr;
    app_frame_rows_.reset();
    if (app_frame_refresh_timer_) {
        lv_timer_delete(app_frame_refresh_timer_);
        app_frame_refresh_timer_ = nullptr;
    }
}

void ScreenLauncher::schedule_app_frame_refresh()
{
    if (!capture_app_frame_ || !app_frame_stale_) return;
    if (app_frame_refresh_timer_) {
        lv_timer_reset(app_frame_refresh_timer_);
        return;
    }
    app_frame_refresh_timer_ = lv_timer_create([](lv_timer_t *t) {
        auto *self = static_cast<ScreenLauncher *>(lv_timer_get_user_data(t));
        if (!self || !self->capture_app_frame_ || !self->app_frame_stale_) {
            if (self && self->app_frame_refresh_timer_) {
                lv_timer_delete(self->app_frame_refresh_timer_);
                self->app_frame_refresh_timer_ = nullptr;
            }
            return;
        }
        if (Display::get_instance().is_scroll_or_drag_active()) {
            return;
        }
        self->app_frame_stale_ = false;
        self->app_frame_last_capture_us_ = 0;
        lv_timer_delete(self->app_frame_refresh_timer_);
        self->app_frame_refresh_timer_ = nullptr;
        lv_obj_t *active = lv_screen_active();
        if (active && active != self->root_ && active != self->init_screen_) {
            lv_obj_invalidate(active);
        }
    }, 280, this);
}

void ScreenLauncher::cache_app_frame(lv_display_t *display, const lv_area_t &area)
{
    if (!capture_app_frame_ || !app_frame_) return;
    const int64_t now_us = esp_timer_get_time();
    // Avoid 2-3.3ms/frame PSRAM copy overhead during animations, scrolling, or video frames.
    // Once initial frame is captured, coalesce subsequent updates into a single 280ms idle snapshot.
    if (app_frame_rows_.all() &&
        (Display::get_instance().is_scroll_or_drag_active() ||
         (app_frame_last_capture_us_ != 0 && (now_us - app_frame_last_capture_us_) < 300000LL))) {
        app_frame_stale_ = true;
        schedule_app_frame_refresh();
        return;
    }
    auto *active = lv_display_get_screen_active(display);
    if (active == root_ || active == init_screen_) return;
    if (app_frame_screen_ && app_frame_screen_ != active) return;
    constexpr int edge = round_ui::kScreenSize;
    const auto *buf = lv_display_get_buf_active(display);
    if (!buf || !buf->data || buf->header.cf != LV_COLOR_FORMAT_RGB565) return;
    const int x = area.x1 - lv_display_get_offset_x(display);
    const int y = area.y1 - lv_display_get_offset_y(display);
    const int width = lv_area_get_width(&area);
    const int height = lv_area_get_height(&area);
    if (x < 0 || y < 0 || width <= 0 || height <= 0 || x + width > edge || y + height > edge) return;
    const bool partial = lv_display_get_render_mode(display) == LV_DISPLAY_RENDER_MODE_PARTIAL;
    const int src_x = partial ? 0 : x;
    const int src_y = partial ? 0 : y;
    const size_t end = static_cast<size_t>(src_y + height - 1) * buf->header.stride +
                       (src_x + width) * sizeof(uint16_t);
    if (src_x + width > buf->header.w || src_y + height > buf->header.h ||
        (src_x + width) * sizeof(uint16_t) > buf->header.stride || end > buf->data_size) return;
    app_frame_screen_ = active;
    app_frame_last_capture_us_ = now_us;
    // Keep only the pixels used by the return animation, in screen coordinates.
    const int col_start = x & 1;
    for (int row = y & 1; row < height; row += 2) {
        const auto *src16 = reinterpret_cast<const uint16_t *>(
            buf->data + static_cast<size_t>(src_y + row) * buf->header.stride +
            static_cast<size_t>(src_x) * sizeof(uint16_t));
        auto *dst = app_frame_ + ((y + row) >> 1) * kReturnPreviewSize;
        int dx = (x + col_start) >> 1;
        for (int col = col_start; col < width; col += 2, ++dx) {
            dst[dx] = src16[col];
        }
        if (width == edge) app_frame_rows_.set((y + row) >> 1);
    }
}

void ScreenLauncher::prepare_app_return()
{
    // Zero-stall RGB565 return path: app_frame_ (180x180 RGB565) is composited directly
    // into the shared 360x360 PSRAM frame during animation (saves ~51ms + 129KB ARGB8888).
    frozen_preview_ready_ = (app_frame_ != nullptr && app_frame_rows_.all());
}

void ScreenLauncher::compose_app_return_frame(int progress)
{
    uint16_t *comp_px = nullptr;
    uint32_t comp_stride = 0;
    const lv_image_dsc_t *comp_dsc = nullptr;
    const uint16_t *snap_px = compositor_.snapshot_px();
    const uint32_t snap_stride = compositor_.snapshot_stride_px();
    if (!app_frame_ || !snap_px || !watch_ui::DialDragCompositor::acquire_shared_comp(&comp_px, &comp_stride, &comp_dsc)) {
        return;
    }

    constexpr int kEdge = round_ui::kScreenSize;
    constexpr int kCenter = kEdge / 2;
    constexpr int kIconR = kIconDiameter / 2;
    constexpr int kIconR2 = kIconR * kIconR;
    const int cx = icon_origin_.x + (kCenter - icon_origin_.x) * progress / 256;
    const int cy = icon_origin_.y + (kCenter - icon_origin_.y) * progress / 256;
    const int minimum_scale = (kIconDiameter * 256 + kReturnPreviewSize / 2) / kReturnPreviewSize;
    const int scale = minimum_scale + (512 - minimum_scale) * progress / 256;
    const int diam = std::clamp((kReturnPreviewSize * scale + 128) >> 8, kIconDiameter, kEdge);
    const float r = diam * 0.5f;
    const float r2 = r * r;
    const int x_start = cx - diam / 2;
    const int y_start = cy - diam / 2;
    const uint32_t inv_diam_fp = static_cast<uint32_t>((kReturnPreviewSize << 16) / std::max(1, diam));

    auto blend565 = [](uint16_t fg, uint16_t bg, uint8_t alpha) -> uint16_t {
        if (alpha == 0) return bg;
        if (alpha >= 252) return fg;
        const uint32_t a = alpha;
        const uint32_t inv = 255u - a;
        const uint32_t rb = (((fg & 0xF81Fu) * a + (bg & 0xF81Fu) * inv) >> 8) & 0xF81Fu;
        const uint32_t g  = (((fg & 0x07E0u) * a + (bg & 0x07E0u) * inv) >> 8) & 0x07E0u;
        return static_cast<uint16_t>(rb | g);
    };

    for (int y = 0; y < kEdge; ++y) {
        const float ldy = (y + 0.5f) - kCenter;
        const float l_in = static_cast<float>(kCenter * kCenter) - ldy * ldy;
        const int lcd_h = (l_in > 0.0f) ? static_cast<int>(std::sqrt(l_in)) : 0;
        const int vx0 = std::max(0, kCenter - lcd_h - 4);
        const int vx1 = std::min(kEdge - 1, kCenter - 1 + lcd_h + 4);
        uint16_t *dst_row = comp_px + static_cast<size_t>(y) * comp_stride;
        const uint16_t *snap_row = snap_px + static_cast<size_t>(y) * snap_stride;

        // 1. Copy Launcher snapshot backdrop span
        std::memcpy(dst_row + vx0, snap_row + vx0, static_cast<size_t>(vx1 - vx0 + 1) * sizeof(uint16_t));

        // 2. Erase resting source icon slot cleanly so no ghost icon shows beneath shrinking app
        const int idy = y - static_cast<int>(icon_origin_.y);
        if (idy >= -kIconR && idy <= kIconR) {
            const int ih = static_cast<int>(std::sqrt(static_cast<float>(kIconR2 - idy * idy)));
            const int ex0 = std::max<int>(vx0, static_cast<int>(icon_origin_.x) - ih - 1);
            const int ex1 = std::min<int>(vx1, static_cast<int>(icon_origin_.x) + ih + 1);
            for (int x = ex0; x <= ex1; ++x) {
                dst_row[x] = motion_erase_color_;
            }
        }

        // 3. Draw circular scaled app_frame_ on top with 1px AA outer edge
        const float dy = (y + 0.5f) - static_cast<float>(cy);
        const float inside = r2 - dy * dy;
        if (inside <= 0.0f) continue;

        const float half_f = std::sqrt(inside);
        const int half = static_cast<int>(half_f);
        const uint8_t edge_a = static_cast<uint8_t>(std::clamp((half_f - static_cast<float>(half)) * 255.0f, 0.0f, 255.0f));
        const int src_y = std::clamp(static_cast<int>((static_cast<uint32_t>(std::max(0, y - y_start)) * inv_diam_fp) >> 16),
                                     0, kReturnPreviewSize - 1);
        const uint16_t *app_row = app_frame_ + static_cast<size_t>(src_y) * kReturnPreviewSize;

        const int ox0 = cx - half;
        const int ox1 = cx + half - 1;
        const int x0 = std::max(vx0, ox0);
        const int x1 = std::min(vx1, ox1);
        if (x0 <= x1) {
            uint32_t sx_fp = static_cast<uint32_t>(std::max(0, x0 - x_start)) * inv_diam_fp;
            for (int x = x0; x <= x1; ++x) {
                const int sx = std::min(static_cast<int>(sx_fp >> 16), kReturnPreviewSize - 1);
                dst_row[x] = app_row[sx];
                sx_fp += inv_diam_fp;
            }
        }
        if (edge_a > 3) {
            const int lx = ox0 - 1;
            if (lx >= vx0 && lx <= vx1) {
                const int sx = std::clamp(static_cast<int>((static_cast<uint32_t>(std::max(0, lx - x_start)) * inv_diam_fp) >> 16),
                                          0, kReturnPreviewSize - 1);
                dst_row[lx] = blend565(app_row[sx], dst_row[lx], edge_a);
            }
            const int rx = ox1 + 1;
            if (rx >= vx0 && rx <= vx1) {
                const int sx = std::clamp(static_cast<int>((static_cast<uint32_t>(std::max(0, rx - x_start)) * inv_diam_fp) >> 16),
                                          0, kReturnPreviewSize - 1);
                dst_row[rx] = blend565(app_row[sx], dst_row[rx], edge_a);
            }
        }
    }
}

void ScreenLauncher::position_app_motion(int progress)
{
    constexpr int kCenter = round_ui::kScreenSize / 2;
    constexpr int kExpandedDiameter = 86;
    const int x = icon_origin_.x + (kCenter - icon_origin_.x) * progress / 256;
    const int y = icon_origin_.y + (kCenter - icon_origin_.y) * progress / 256;
    if (motion_icon_) {
        const int diameter = kIconDiameter + (kExpandedDiameter - kIconDiameter) * progress / 256;
        lv_obj_set_size(motion_icon_, diameter, diameter);
        lv_obj_set_pos(motion_icon_, x - diameter / 2, y - diameter / 2);
        lv_obj_set_style_bg_opa(app_motion_, std::min(255, progress * 2), 0);
    }
    if (motion_page_ && motion_using_comp_) {
        compose_app_return_frame(progress);
        lv_obj_invalidate(motion_page_);
    }
}

void ScreenLauncher::clear_app_motion()
{
    if (app_open_hold_) {
        lv_timer_delete(app_open_hold_);
        app_open_hold_ = nullptr;
    }
    if (app_motion_) {
        lv_obj_delete(app_motion_);
        app_motion_ = motion_icon_ = motion_page_ = nullptr;
    }
    if (motion_backdrop_) {
        lv_obj_delete(motion_backdrop_);
        motion_backdrop_ = nullptr;
    }
    if (motion_hiding_panel_) {
        motion_hiding_panel_ = false;
        if (root_) lv_obj_set_style_bg_opa(root_, LV_OPA_COVER, 0);
        if (panel_) lv_obj_remove_flag(panel_, LV_OBJ_FLAG_HIDDEN);
    }
    motion_using_comp_ = false;
    if (source_icon_) {
        lv_obj_set_style_opa(source_icon_, LV_OPA_COVER, 0);
        source_icon_ = nullptr;
    }
    frozen_preview_ready_ = false;
}

void ScreenLauncher::finish_app_motion()
{
    auto &display = Display::get_instance();
    if (opening_app_ && is_active_.load(std::memory_order_acquire) &&
        !watch_intercom::foreground_call() && !watch_intercom::monitor_page_visible()) {
        netease_trace::mark(netease_trace::Step::Launcher, 3);
        ESP_LOGI("LauncherMotion", "Opening %s: animation complete", launch_action_.c_str());
        if (display.trigger_ui_action(launch_action_)) return;
    }
    clear_app_motion();
}

void ScreenLauncher::start_app_motion(bool opening)
{
    opening_app_ = opening;
    motion_using_comp_ = false;
    motion_hiding_panel_ = false;
    if (source_icon_) {
        if (auto *capsule = lv_obj_get_parent(source_icon_)) {
            motion_erase_color_ = lv_color_to_u16(lv_obj_get_style_bg_color(capsule, LV_PART_MAIN));
        } else {
            motion_erase_color_ = lv_color_to_u16(watch_ui::lv_col(watch_ui::theme().surface));
        }
    } else {
        motion_erase_color_ = lv_color_to_u16(watch_ui::lv_col(watch_ui::theme().surface));
    }

    // Prepare static RGB565 Launcher snapshot backdrop (eliminates 14-capsule live redraws on every motion frame).
    uint16_t *comp_px = nullptr;
    uint32_t comp_stride = 0;
    const lv_image_dsc_t *comp_dsc = nullptr;
    const bool need_fresh_snap = (!opening && saved_scroll_y_ != 0) || compositor_.is_mirror_stale() || !compositor_.has_snapshot();
    if (need_fresh_snap) {
        (void)compositor_.capture_from_panel();
    }
    const bool comp_ready = compositor_.has_snapshot() &&
                            watch_ui::DialDragCompositor::acquire_shared_comp(&comp_px, &comp_stride, &comp_dsc);

    if (comp_ready && (opening || launch_action_ == "OpenCamera")) {
        const uint16_t *snap_px = compositor_.snapshot_px();
        const uint32_t snap_stride = compositor_.snapshot_stride_px();
        constexpr int kEdge = round_ui::kScreenSize;
        constexpr int kIconR = kIconDiameter / 2;
        constexpr int kIconR2 = kIconR * kIconR;
        for (int y = 0; y < kEdge; ++y) {
            uint16_t *dst_row = comp_px + static_cast<size_t>(y) * comp_stride;
            std::memcpy(dst_row, snap_px + static_cast<size_t>(y) * snap_stride,
                        static_cast<size_t>(kEdge) * sizeof(uint16_t));
            const int idy = y - static_cast<int>(icon_origin_.y);
            if (idy >= -kIconR && idy <= kIconR) {
                const int ih = static_cast<int>(std::sqrt(static_cast<float>(kIconR2 - idy * idy)));
                const int ex0 = std::max<int>(0, static_cast<int>(icon_origin_.x) - ih - 1);
                const int ex1 = std::min<int>(kEdge - 1, static_cast<int>(icon_origin_.x) + ih + 1);
                for (int x = ex0; x <= ex1; ++x) dst_row[x] = motion_erase_color_;
            }
        }
        motion_backdrop_ = lv_image_create(root_);
        if (motion_backdrop_) {
            lv_obj_set_pos(motion_backdrop_, 0, 0);
            lv_obj_set_size(motion_backdrop_, kEdge, kEdge);
            lv_obj_remove_flag(motion_backdrop_, LV_OBJ_FLAG_CLICKABLE);
            lv_obj_remove_flag(motion_backdrop_, LV_OBJ_FLAG_SCROLLABLE);
            lv_image_set_src(motion_backdrop_, comp_dsc);
            if (panel_) lv_obj_add_flag(panel_, LV_OBJ_FLAG_HIDDEN);
            if (root_) lv_obj_set_style_bg_opa(root_, LV_OPA_TRANSP, 0);
            motion_hiding_panel_ = true;
        }
    }

    app_motion_ = lv_obj_create(root_);
    if (!app_motion_) {
        clear_app_motion();
        finish_app_motion();
        return;
    }
    lv_obj_remove_style_all(app_motion_);
    lv_obj_set_size(app_motion_, round_ui::kScreenSize, round_ui::kScreenSize);
    lv_obj_set_style_bg_color(app_motion_, lv_color_black(), 0);
    lv_obj_remove_flag(app_motion_, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_add_flag(app_motion_, LV_OBJ_FLAG_CLICKABLE);
    // A camera frame is never cached. Reverse the original icon motion without
    // touching the sensor or holding on to a preview buffer during teardown.
    if (opening || launch_action_ == "OpenCamera") {
        const auto entry = std::find_if(std::begin(kEntries), std::end(kEntries), [this](const Entry &e) {
            return launch_action_ == e.action;
        });
        if (entry == std::end(kEntries)) {
            finish_app_motion();
            return;
        }
        netease_trace::mark(netease_trace::Step::Launcher, 2, static_cast<int>(entry - std::begin(kEntries)));
        // Grow an opaque circle around the original vector glyph at its native resolution.
        motion_icon_ = lv_obj_create(app_motion_);
        if (!motion_icon_) {
            finish_app_motion();
            return;
        }
        lv_obj_remove_style_all(motion_icon_);
        lv_obj_remove_flag(motion_icon_, LV_OBJ_FLAG_SCROLLABLE);
        lv_obj_set_style_radius(motion_icon_, LV_RADIUS_CIRCLE, 0);
        lv_obj_set_style_bg_color(motion_icon_, lv_color_hex(entry->tint), 0);
        lv_obj_set_style_bg_opa(motion_icon_, LV_OPA_COVER, 0);
        if (auto *icon = create_app_icon(motion_icon_, *entry)) lv_obj_center(icon);
        else {
            finish_app_motion();
            return;
        }
    } else if (frozen_preview_ready_ && comp_ready) {
        motion_page_ = lv_image_create(app_motion_);
        if (!motion_page_) {
            clear_app_motion();
            return;
        }
        lv_obj_set_pos(motion_page_, 0, 0);
        lv_obj_set_size(motion_page_, round_ui::kScreenSize, round_ui::kScreenSize);
        lv_obj_remove_flag(motion_page_, LV_OBJ_FLAG_CLICKABLE);
        lv_obj_remove_flag(motion_page_, LV_OBJ_FLAG_SCROLLABLE);
        lv_image_set_src(motion_page_, comp_dsc);
        motion_using_comp_ = true;
        if (panel_) lv_obj_add_flag(panel_, LV_OBJ_FLAG_HIDDEN);
        if (root_) lv_obj_set_style_bg_opa(root_, LV_OPA_TRANSP, 0);
        motion_hiding_panel_ = true;
    }
    if (source_icon_) lv_obj_set_style_opa(source_icon_, LV_OPA_TRANSP, 0);
    // Do not present the unscaled preview at the top-left for the first tick.
    position_app_motion(opening ? 0 : 256);
    const uint32_t duration = opening ? 185 : 205;
    const bool hold_icon = opening && launch_action_ == "OpenNetease";
    Display::get_instance().lock_input_for_ms(duration + (hold_icon ? kNeteaseIconHoldMs : 0) + 16);
    if (!watch_ui::animate_progress(app_motion_, this, opening ? 0 : 256, opening ? 256 : 0,
            duration, [](lv_anim_t *a, int32_t progress) {
                static_cast<ScreenLauncher *>(lv_anim_get_user_data(a))->position_app_motion(progress);
            }, [](lv_anim_t *a) {
                auto *self = static_cast<ScreenLauncher *>(lv_anim_get_user_data(a));
                if (self->opening_app_ && self->launch_action_ == "OpenNetease") {
                    self->app_open_hold_ = lv_timer_create([](lv_timer_t *timer) {
                        auto *launcher = static_cast<ScreenLauncher *>(lv_timer_get_user_data(timer));
                        launcher->app_open_hold_ = nullptr;
                        launcher->finish_app_motion();
                    }, kNeteaseIconHoldMs, self);
                    if (self->app_open_hold_) {
                        lv_timer_set_repeat_count(self->app_open_hold_, 1);
                        ESP_LOGI("LauncherMotion", "Opening OpenNetease: icon centered");
                        return;
                    }
                }
                self->finish_app_motion();
            })) finish_app_motion();
}

void ScreenLauncher::mirror_live_flush(lv_display_t *display, const lv_area_t &area, bool is_scrolling)
{
    if (!is_active_.load(std::memory_order_acquire) || app_motion_ != nullptr) return;
    compositor_.mirror_live_flush(display, area, is_scrolling);
}

bool ScreenLauncher::poll_background_snapshot()
{
    if (is_active_.load(std::memory_order_acquire) || !root_ || !panel_) return false;
    if (!bg_services_primed_) {
        bg_services_primed_ = true;
        refresh_header(true);
    }
    const bool calibrated = watch_clock::is_calibrated();
    const char *offline_txt = calibrated ? nullptr : watch_clock::offline_status_label();
    time_t now = time(nullptr);
    struct tm tm_now = {};
    if (calibrated) localtime_r(&now, &tm_now);
    const auto batt = battery::get();
    const uint32_t theme_id = static_cast<uint32_t>(watch_ui::current_theme_id());
    const int pct = batt.valid ? std::clamp(batt.percent, 0, 100) : 50;
    const uint32_t time_key = calibrated
        ? static_cast<uint32_t>((tm_now.tm_hour * 60 + tm_now.tm_min) & 0x7FF)
        : (0x800u | (std::strcmp(offline_txt, "无网络连接") == 0 ? 1u : 2u));
    const uint64_t sig = (static_cast<uint64_t>(theme_id) << 40) |
                         (static_cast<uint64_t>(time_key) << 24) |
                         (static_cast<uint64_t>(pct & 0x7F) << 12) |
                         (static_cast<uint64_t>(batt.valid && batt.charging ? 1u : 0u) << 8) |
                         (static_cast<uint64_t>(wifi_connected_ ? 1u : 0u) << 4) |
                         (static_cast<uint64_t>(bt_connected_ ? 1u : 0u));
    const bool dirty = compositor_.consume_dirty();
    if (compositor_.has_snapshot() && !dirty && sig == last_snapshot_sig_) {
        return false;
    }
    if (applied_theme_ != theme_id) {
        apply_theme_styles();
    }
    if (menu_ != nullptr && lv_obj_get_scroll_y(menu_) != 0) {
        lv_obj_stop_scroll_anim(menu_);
        lv_obj_update_layout(menu_);
        lv_obj_scroll_to_y(menu_, 0, LV_ANIM_OFF);
        update_capsule_widths(menu_);
        update_focused_item(menu_);
    }
    saved_scroll_y_ = 0;
    if (time_label_ != nullptr) {
        if (calibrated) {
            char buf[16];
            snprintf(buf, sizeof(buf), "%02d:%02d", tm_now.tm_hour, tm_now.tm_min);
            if (lv_obj_get_style_text_font(time_label_, LV_PART_MAIN) != &font_ui_20) {
                lv_obj_set_style_text_font(time_label_, &font_ui_20, 0);
                lv_obj_set_width(time_label_, LV_SIZE_CONTENT);
                lv_label_set_long_mode(time_label_, LV_LABEL_LONG_CLIP);
            }
            if (std::strcmp(lv_label_get_text(time_label_), buf) != 0) {
                lv_label_set_text(time_label_, buf);
            }
        } else {
            if (lv_obj_get_style_text_font(time_label_, LV_PART_MAIN) != &font_ui_14) {
                lv_obj_set_style_text_font(time_label_, &font_ui_14, 0);
                lv_obj_set_width(time_label_, 62);
                lv_label_set_long_mode(time_label_, LV_LABEL_LONG_SCROLL_CIRCULAR);
            }
            if (std::strcmp(lv_label_get_text(time_label_), offline_txt) != 0) {
                lv_label_set_text(time_label_, offline_txt);
            }
        }
    }
    if (batt_body_ != nullptr && batt_fill_ != nullptr && batt_nub_ != nullptr) {
        const uint32_t c = (batt.valid && batt.charging) ? 0x30D158
                         : ((batt.valid && pct <= 15) ? 0xFF453A : 0x8E8E93);
        const int fill_w = std::max(2, (pct * 18 + 50) / 100);
        lv_obj_set_width(batt_fill_, fill_w);
        lv_obj_set_style_border_color(batt_body_, lv_color_hex(c), 0);
        lv_obj_set_style_bg_color(batt_fill_, lv_color_hex(c), 0);
        lv_obj_set_style_bg_color(batt_nub_, lv_color_hex(c), 0);
    }
    if (compositor_.capture_from_panel()) {
        last_snapshot_sig_ = sig;
        return true;
    }
    return false;
}

void ScreenLauncher::refresh_header(bool background)
{
    if (time_label_ != nullptr) {
        if (watch_clock::is_calibrated()) {
            char buf[16];
            time_t now = time(nullptr);
            struct tm tm_now = {};
            localtime_r(&now, &tm_now);
            snprintf(buf, sizeof(buf), "%02d:%02d", tm_now.tm_hour, tm_now.tm_min);
            if (lv_obj_get_style_text_font(time_label_, LV_PART_MAIN) != &font_ui_20) {
                lv_obj_set_style_text_font(time_label_, &font_ui_20, 0);
                lv_obj_set_width(time_label_, LV_SIZE_CONTENT);
                lv_label_set_long_mode(time_label_, LV_LABEL_LONG_CLIP);
            }
            if (std::strcmp(lv_label_get_text(time_label_), buf) != 0) {
                lv_label_set_text(time_label_, buf);
            }
        } else {
            const char *txt = watch_clock::offline_status_label();
            if (lv_obj_get_style_text_font(time_label_, LV_PART_MAIN) != &font_ui_14) {
                lv_obj_set_style_text_font(time_label_, &font_ui_14, 0);
                lv_obj_set_width(time_label_, 62);
                lv_label_set_long_mode(time_label_, LV_LABEL_LONG_SCROLL_CIRCULAR);
            }
            if (std::strcmp(lv_label_get_text(time_label_), txt) != 0) {
                lv_label_set_text(time_label_, txt);
            }
        }
    }

    if (batt_body_ != nullptr && batt_fill_ != nullptr && batt_nub_ != nullptr) {
        const auto batt = battery::get();
        const int pct = batt.valid ? std::clamp(batt.percent, 0, 100) : 50;
        /* Minimalist watch style: neutral gray when discharging, green when charging, coral if <=15% */
        const uint32_t c = (batt.valid && batt.charging) ? 0x30D158
                         : ((batt.valid && pct <= 15) ? 0xFF453A : 0x8E8E93);
        const int fill_w = std::max(2, (pct * 18 + 50) / 100);
        lv_obj_set_width(batt_fill_, fill_w);
        lv_obj_set_style_border_color(batt_body_, lv_color_hex(c), 0);
        lv_obj_set_style_bg_color(batt_fill_, lv_color_hex(c), 0);
        lv_obj_set_style_bg_color(batt_nub_, lv_color_hex(c), 0);
    }

    if (WifiHelper::is_available()) {
        WifiHelper::call_function_async(WifiHelper::FunctionId::GetGeneralState,
        [this, background](service::FunctionResult && res) {
            bool connected = false;
            if (res.success && res.has_data()) {
                connected = (res.get_data<std::string>() == "Connected");
            }
            if (!background && !is_active_.load(std::memory_order_acquire)) {
                return;
            }
            Display::get_instance().send_display_task([this, connected]() {
                if (wifi_icon_ == nullptr) {
                    return;
                }
                const bool changed = (wifi_connected_ != connected);
                wifi_connected_ = connected;
                lv_obj_set_style_text_color(
                    wifi_icon_, lv_color_hex(connected ? watch_ui::C_GREEN : watch_ui::C_SUB), 0
                );
                if (changed && !is_active_.load(std::memory_order_acquire)) {
                    compositor_.mark_dirty();
                }
            });
        });
    }

    if (BtSpeakerHelper::is_available()) {
        BtSpeakerHelper::call_function_async(BtSpeakerHelper::FunctionId::GetState,
        [this, background](service::FunctionResult && res) {
            bool connected = false;
            if (res.success && res.has_data()) {
                BtSpeakerHelper::State st{};
                if (BROOKESIA_DESCRIBE_FROM_JSON(res.get_data<boost::json::object>(), st)) {
                    connected = st.is_connected;
                }
            }
            if (!background && !is_active_.load(std::memory_order_acquire)) {
                return;
            }
            Display::get_instance().send_display_task([this, connected]() {
                if (bt_icon_ == nullptr) {
                    return;
                }
                const bool changed = (bt_connected_ != connected);
                bt_connected_ = connected;
                lv_obj_set_style_text_color(
                    bt_icon_, lv_color_hex(connected ? watch_ui::C_GREEN : watch_ui::C_SUB), 0
                );
                if (changed && !is_active_.load(std::memory_order_acquire)) {
                    compositor_.mark_dirty();
                }
            });
        });
    }
}

bool ScreenLauncher::on_enter(const std::string &from_state, const std::string &action)
{
    BROOKESIA_LOG_TRACE_GUARD_WITH_THIS();
    BROOKESIA_LOGI("Entering '%1%' from '%2%' with action '%3%'", get_name(), from_state, action);
    netease_trace::mark(netease_trace::Step::Launcher, 1);

    is_active_.store(true, std::memory_order_release);
    if (root_ == nullptr) {
        init_screen_ = lv_screen_active();
        build_ui();
    }
    if (applied_theme_ != static_cast<uint32_t>(watch_ui::current_theme_id())) {
        apply_theme_styles();
    }

    auto &display = Display::get_instance();
    const bool follow = display.is_follow_drag();
    const bool from_emote = from_state == BROOKESIA_DESCRIBE_TO_STR(DisplayScreen::Emote);
    const bool app_return = !launched_state_.empty() && launched_state_ == from_state;
    if (app_return) {
        prepare_app_return();
        ESP_LOGI("LauncherMotion", "Return from %s: cached frame=%s", from_state.c_str(),
                 frozen_preview_ready_ ? "ready" : "unavailable");
    }
    clear_app_frame();
    if (menu_ != nullptr) {
        const int32_t target_y = from_emote ? 0 : std::max<int32_t>(0, saved_scroll_y_);
        if (from_emote) lv_obj_stop_scroll_anim(menu_);
        if (lv_obj_get_scroll_y(menu_) != target_y) {
            lv_obj_update_layout(menu_);
            lv_obj_scroll_to_y(menu_, target_y, LV_ANIM_OFF);
            update_capsule_widths(menu_);
            update_focused_item(menu_);
        }
    }
    if (panel_ != nullptr) {
        lv_anim_delete(panel_, nullptr);
        if (follow || from_emote) {
            const int offset = follow ? display.follow_offset() : 36;
            if (!follow && !compositor_.has_snapshot()) {
                refresh_header(false);
            }
            compositor_.set_offset(offset);
        } else {
            compositor_.reset();
        }
    }
    lv_screen_load(root_);
    if (!follow && !from_emote) {
        refresh_header(false);
    }
    if (app_return && menu_ && (frozen_preview_ready_ || launch_action_ == "OpenCamera")) {
        const auto count = lv_obj_get_child_count(menu_);
        for (uint32_t i = 0; i < count && i < kItemCount; ++i) {
            if (launch_action_ != kEntries[i].action) continue;
            auto *slot = lv_obj_get_child(menu_, static_cast<int32_t>(i));
            auto *item = slot ? lv_obj_get_child(slot, 0) : nullptr;
            source_icon_ = item ? lv_obj_get_child(item, 0) : nullptr;
            // Scrolling can finish after the tap. Use the restored slot as the
            // destination so the last animation frame matches the actual icon.
            if (source_icon_) {
                lv_obj_update_layout(menu_);
                lv_area_t area;
                lv_obj_get_coords(source_icon_, &area);
                icon_origin_ = {(area.x1 + area.x2 + 1) / 2, (area.y1 + area.y2 + 1) / 2};
            }
            break;
        }
        launched_state_.clear();
        start_app_motion(false);
    } else {
        launched_state_.clear();
    }

    if (!display.set_active_source_role(Display::DrawSource::Lvgl, [this, follow, from_emote]() {
            if (!is_active_.load(std::memory_order_acquire)) {
                return;
            }
            auto &display = Display::get_instance();
            if (follow) {
                if (display.pending_touch_frame_us_ != 0) {
                    lv_obj_invalidate(root_);
                }
            } else if (from_emote && !display.is_follow_drag() && !display.follow_settling_) {
                settle_drag(true);
            }
        })) {
        display.follow_active_.store(false, std::memory_order_release);
        display.follow_settling_ = false;
        display.pending_touch_frame_us_ = 0;
        return false;
    }

    if (clock_timer_ == nullptr) {
        clock_timer_ = lv_timer_create([](lv_timer_t *t) {
            auto *self = static_cast<ScreenLauncher *>(lv_timer_get_user_data(t));
            if (self != nullptr && self->is_active_.load(std::memory_order_acquire) &&
                    !Display::get_instance().is_interaction_busy()) {
                self->refresh_header();
            }
        }, 5000, this);
    }

#if UI_DEBUG_SHOT
    auto *shot_timer = lv_timer_create([](lv_timer_t * timer) {
        auto *self = static_cast<ScreenLauncher *>(lv_timer_get_user_data(timer));
        if (self) {
            self->dump_screenshot();
        }
    }, 1500, this);
    lv_timer_set_repeat_count(shot_timer, 1);
#endif

    return true;
}

bool ScreenLauncher::on_exit(const std::string &to_state, const std::string &action)
{
    netease_trace::mark(netease_trace::Step::Launcher, 0);
    Display::get_instance().cancel_transition_sample(true);
    BROOKESIA_LOG_TRACE_GUARD_WITH_THIS();
    BROOKESIA_LOGI("Exiting '%1%' to '%2%' with action '%3%'", get_name(), to_state, action);

    is_active_.store(false, std::memory_order_release);
    if (clock_timer_ != nullptr) {
        lv_timer_delete(clock_timer_);
        clock_timer_ = nullptr;
    }
    auto &display = Display::get_instance();
    display.follow_settling_ = false;
    const bool to_emote = to_state == BROOKESIA_DESCRIBE_TO_STR(DisplayScreen::Emote);
    if (app_motion_) {
        if (opening_app_ && !to_emote && action == launch_action_) {
            launched_state_ = to_state;
            clear_app_frame();
            // The camera owns a live capture buffer. Keep its media path outside the page cache.
            capture_app_frame_ = launch_action_ != "OpenCamera";
            if (capture_app_frame_ && !app_frame_) {
                app_frame_ = static_cast<uint16_t *>(heap_caps_malloc(
                    kReturnPreviewSize * kReturnPreviewSize * sizeof(uint16_t), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
            }
        }
        clear_app_motion();
    }
    if (menu_ != nullptr) {
        const int32_t cur_y = std::max<int32_t>(0, lv_obj_get_scroll_y(menu_));
        if (to_emote && cur_y != 0) {
            compositor_.mark_dirty();
        }
        saved_scroll_y_ = to_emote ? 0 : cur_y;
    }
    if (panel_ != nullptr) {
        lv_anim_delete(panel_, nullptr);
        if (!to_emote) {
            compositor_.reset(false);
        } else {
            compositor_.pause_live_anims();
        }
    }
    if (!to_emote) {
        show_frozen_emote(false);
        if (init_screen_ != nullptr) {
            lv_screen_load(init_screen_);
        }
    }
    return true;
}

void ScreenLauncher::dump_screenshot()
{
    dump_screen_jpeg("SHOTL");
}
