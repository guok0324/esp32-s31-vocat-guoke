/*
 * SPDX-FileCopyrightText: 2026 Espressif Systems (Shanghai) CO LTD
 *
 * SPDX-License-Identifier: CC0-1.0
 */
#pragma once

#include <cstdint>
#include <functional>

#include "lvgl.h"

namespace watch_ui {

enum class ThemeId : uint8_t {
    Obsidian = 0, // A: 黑曜精密表盘
    Nocturne = 1, // B: 星夜萌宠拟物
    Swiss    = 2, // C: 瑞士极简几何
    Count    = 3,
};

struct ThemePalette {
    ThemeId id;
    const char *name;       // Full Chinese title
    const char *short_name; // Compact badge title
    const char *desc;       // Subtitle in Settings picker

    /* Exact RGB565-quantized solid surface tiers (zero gradient banding on ST77916) */
    uint32_t bg;
    uint32_t surface;
    uint32_t surface_hi;
    uint32_t surface_press;
    uint32_t track;
    uint32_t rim;

    /* High-contrast text roles (>= 16:1 primary, >= 6.2:1 secondary) */
    uint32_t text;
    uint32_t text_sub;

    /* Semantic & personality accents */
    uint32_t accent;        // Primary accent (Wi-Fi / BT / active focus / sliders)
    uint32_t accent_fg;     // High-contrast glyph color on top of solid accent
    uint32_t accent_soft;   // Subtle tinted surface
    uint32_t accent_alt;    // Secondary accent (Music progress / solid disc / badges)
    uint32_t accent_alt_fg; // Glyph color on top of solid accent_alt
    uint32_t ai_orb;        // Companion accent
    uint32_t success;       // Battery charge / connected
    uint32_t warn;          // Brightness / alarm / weather icon
    uint32_t danger;        // Mute / delete / recording

    /* Solid zero-banding Weather skies */
    uint32_t weather_day;
    uint32_t weather_night;
    uint32_t weather_rain;

    /* Shape & border language */
    int16_t card_radius;
    int16_t card_border_w;
    uint32_t card_border_col;
};

/* Retrieve the currently active theme palette (thread-safe read). */
const ThemePalette &theme();

/* Retrieve a specific theme palette by index (clamped 0..2). */
const ThemePalette &palette_for(ThemeId id);
const ThemePalette &palette_for(int index);

/* Active theme id (0..2). */
ThemeId current_theme_id();

/* Initialize theme ID before LVGL starts (no UI calls, safe at early boot). */
void init_theme_id(int index);

/* Set active theme immediately (must be called on Display/LVGL thread for UI refresh,
 * or pass persist=true to also save to NVS via watch_config). Safe from any thread
 * when called via apply_theme_async(). */
void set_theme_on_lvgl(ThemeId id);
void set_theme(int index, bool persist = true);

/* Register a callback invoked on the LVGL thread whenever the theme changes.
 * Returns a listener token (can be unregistered in destructor). */
uint32_t add_theme_listener(std::function<void()> cb);
void remove_theme_listener(uint32_t token);

inline lv_color_t lv_col(uint32_t hex)
{
    return lv_color_hex(hex);
}

} // namespace watch_ui
