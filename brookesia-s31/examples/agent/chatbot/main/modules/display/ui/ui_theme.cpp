/*
 * SPDX-FileCopyrightText: 2026 Espressif Systems (Shanghai) CO LTD
 *
 * SPDX-License-Identifier: CC0-1.0
 */
#include "ui_theme.hpp"

#include <algorithm>
#include <atomic>
#include <mutex>
#include <utility>
#include <vector>

#include "modules/config/watch_config.hpp"
#include "modules/display/display.hpp"

namespace watch_ui {
namespace {

/* All hex values sit directly on 16-bit RGB565 (5-6-5) steps so solid fills
 * render with zero banding and maximum contrast on the 360x360 ST77916 panel. */
constexpr ThemePalette kPalettes[3] = {
    // 0: A - Obsidian Horology (玄黑精密表盘)
    {
        .id = ThemeId::Obsidian,
        .name = "玄黑精密表盘",
        .short_name = "玄黑精密",
        .desc = "纯黑表镜 · 深炭蓝灰 · 冰电蓝",
        .bg = 0x000000,
        .surface = 0x181C21,
        .surface_hi = 0x212831,
        .surface_press = 0x293442,
        .track = 0x182029,
        .rim = 0x314152,
        .text = 0xF7FAFF,
        .text_sub = 0x8C9BA5,
        .accent = 0x39BEF7,
        .accent_fg = 0x000810,
        .accent_soft = 0x102839,
        .accent_alt = 0x39BEF7,
        .accent_alt_fg = 0x000810,
        .ai_orb = 0x39BEF7,
        .success = 0x21C65A,
        .warn = 0xF7B631,
        .danger = 0xF7455A,
        .weather_day = 0x184D8C,
        .weather_night = 0x102039,
        .weather_rain = 0x21384A,
        .card_radius = 22,
        .card_border_w = 0,
        .card_border_col = 0x000000,
    },
    // 1: B - Nocturne Companion (星夜萌宠拟物)
    {
        .id = ThemeId::Nocturne,
        .name = "星夜萌宠拟物",
        .short_name = "星夜萌宠",
        .desc = "暖黑石板 · 大圆角 · 薄荷暖橙",
        .bg = 0x080808,
        .surface = 0x181821,
        .surface_hi = 0x212431,
        .surface_press = 0x313042,
        .track = 0x181C29,
        .rim = 0x39384A,
        .text = 0xFFFBF7,
        .text_sub = 0xA59EA5,
        .accent = 0x4AD2C6,
        .accent_fg = 0x081010,
        .accent_soft = 0x211C39,
        .accent_alt = 0xFF8A5A,
        .accent_alt_fg = 0x100800,
        .ai_orb = 0xA58AF7,
        .success = 0x31D284,
        .warn = 0xFFCA5A,
        .danger = 0xFF596B,
        .weather_day = 0x18496B,
        .weather_night = 0x181431,
        .weather_rain = 0x213042,
        .card_radius = 26,
        .card_border_w = 0,
        .card_border_col = 0x000000,
    },
    // 2: C - Chrono Swiss Dark (瑞士极简几何)
    {
        .id = ThemeId::Swiss,
        .name = "瑞士极简几何",
        .short_name = "瑞士极简",
        .desc = "纯粹纯黑 · 石墨块 · 信号橙",
        .bg = 0x000000,
        .surface = 0x181818,
        .surface_hi = 0x292829,
        .surface_press = 0x393839,
        .track = 0x212021,
        .rim = 0x393839,
        .text = 0xFFFFFF,
        .text_sub = 0x9C9C9C,
        .accent = 0xFF5500,
        .accent_fg = 0xFFFFFF,
        .accent_soft = 0x212021,
        .accent_alt = 0xFF5500,
        .accent_alt_fg = 0xFFFFFF,
        .ai_orb = 0xFF5500,
        .success = 0x21C65A,
        .warn = 0xFFAE00,
        .danger = 0xF73939,
        .weather_day = 0x101821,
        .weather_night = 0x080C10,
        .weather_rain = 0x181C21,
        .card_radius = 18,
        .card_border_w = 1,
        .card_border_col = 0x292829,
    },
};

std::atomic<uint8_t> s_active_id{0};
std::mutex s_listener_mu;
uint32_t s_next_token = 1;
struct ListenerEntry {
    uint32_t token;
    std::function<void()> cb;
};
std::vector<ListenerEntry> s_listeners;

} // namespace

const ThemePalette &palette_for(ThemeId id)
{
    const uint8_t idx = std::min<uint8_t>(static_cast<uint8_t>(id), 2);
    return kPalettes[idx];
}

const ThemePalette &palette_for(int index)
{
    return kPalettes[std::clamp(index, 0, 2)];
}

ThemeId current_theme_id()
{
    return static_cast<ThemeId>(std::min<uint8_t>(s_active_id.load(std::memory_order_acquire), 2));
}

const ThemePalette &theme()
{
    return kPalettes[std::min<uint8_t>(s_active_id.load(std::memory_order_acquire), 2)];
}

void init_theme_id(int index)
{
    s_active_id.store(static_cast<uint8_t>(std::clamp(index, 0, 2)), std::memory_order_release);
}

void set_theme_on_lvgl(ThemeId id)
{
    const uint8_t idx = std::min<uint8_t>(static_cast<uint8_t>(id), 2);
    s_active_id.store(idx, std::memory_order_release);

    std::vector<std::function<void()>> snapshot;
    {
        std::lock_guard<std::mutex> lock(s_listener_mu);
        snapshot.reserve(s_listeners.size());
        for (const auto &e : s_listeners) {
            if (e.cb) snapshot.push_back(e.cb);
        }
    }
    for (auto &fn : snapshot) {
        fn();
    }
    if (lv_obj_t *scr = lv_screen_active(); scr != nullptr) {
        lv_obj_invalidate(scr);
    }
}

void set_theme(int index, bool persist)
{
    const int clamped = std::clamp(index, 0, 2);
    const ThemeId tid = static_cast<ThemeId>(clamped);
    s_active_id.store(static_cast<uint8_t>(clamped), std::memory_order_release);

    if (persist) {
        Display::get_instance().post_backend_task([clamped]() {
            watch_config::update_and_save([clamped](watch_config::Config &cfg) {
                cfg.ui_theme = clamped;
            });
        });
    }

    Display::get_instance().send_display_task([tid]() {
        set_theme_on_lvgl(tid);
    });
}

uint32_t add_theme_listener(std::function<void()> cb)
{
    std::lock_guard<std::mutex> lock(s_listener_mu);
    const uint32_t tok = s_next_token++;
    s_listeners.push_back({tok, std::move(cb)});
    return tok;
}

void remove_theme_listener(uint32_t token)
{
    if (token == 0) return;
    std::lock_guard<std::mutex> lock(s_listener_mu);
    s_listeners.erase(
        std::remove_if(s_listeners.begin(), s_listeners.end(),
                       [token](const ListenerEntry &e) { return e.token == token; }),
        s_listeners.end());
}

} // namespace watch_ui
