/*
 * SPDX-FileCopyrightText: 2026 Espressif Systems (Shanghai) CO LTD
 *
 * SPDX-License-Identifier: CC0-1.0
 */
#pragma once

#include <cstdint>
#include "lvgl.h"
#include "ui_theme.hpp"

namespace watch_ui {

/* Apply solid zero-banding RGB565 background from active theme. */
void apply_screen_bg(lv_obj_t *obj);

/* Apply theme-aware card styling (surface or surface_hi, theme radius & optional hairline). */
void apply_theme_card(lv_obj_t *obj, bool elevated = false, int radius_override = -1);

/* Apply instant press highlight using active theme's surface_press. */
void apply_theme_press(lv_obj_t *obj);

/* Apply theme-aware circular button styling (filled disc, zero cheap neon border). */
void apply_circle_button(lv_obj_t *obj, uint32_t bg_hex, uint32_t pressed_hex = 0);

/* Centered round-safe top grabber bar (36x4). */
lv_obj_t *create_grab_bar(lv_obj_t *parent, int y = 14);
void restyle_grab_bar(lv_obj_t *bar);

/* Centered round-safe top pill header (strictly inside W_safe(30) = 168px). */
lv_obj_t *create_top_pill(lv_obj_t *parent, const char *text, int y = 20, int w = 164,
                          lv_obj_t **label_out = nullptr, bool muted_text = false);
void restyle_top_pill(lv_obj_t *pill, lv_obj_t *label, bool muted_text = false);

/* Solid filled circular icon badge (e.g. Notifications Music disc, Alarm disc). */
lv_obj_t *create_solid_icon_disc(lv_obj_t *parent, int diameter, uint32_t bg_hex,
                                 uint32_t fg_hex, const char *symbol, const lv_font_t *font,
                                 lv_obj_t **icon_out = nullptr);

/* Wide capsule slider (Brightness / Volume in Control Center). */
void style_capsule_slider(lv_obj_t *slider, uint32_t fill_hex);

/* Solid accent-filled card/row (high-contrast solid fill, zero wireframe outline). */
void apply_solid_accent_card(lv_obj_t *obj, bool use_alt = false, int radius_override = -1);

/* Sleek 4px vertical solid status stripe anchored inside left edge of a solid card. */
lv_obj_t *create_accent_stripe(lv_obj_t *parent, int height, uint32_t color_hex, int x = 10);

/* Solid filled rounded pill button / badge (zero border). */
lv_obj_t *create_solid_pill(lv_obj_t *parent, const char *text, uint32_t bg_hex, uint32_t fg_hex,
                            int w, int h, lv_obj_t **label_out = nullptr);

/* Signature Watch OS v4.0 perimeter orbital ring (356x356 hugging the glass bezel).
 * Spinning mode keeps the 356x356 track 100% STATIC and orbits 7 tiny micro-beads
 * along r=176 at ~18 FPS (<0.5% screen dirty area, ZERO interior widget redraws!)
 * while auto-yielding during touch/drag/scroll for 60 FPS input responsiveness.
 * Progress mode uses the static arc indicator and short-circuits unchanged pcts. */
struct OrbitalRing {
    static constexpr int kBeadCount = 7;
    lv_obj_t *arc = nullptr;
    lv_obj_t *beads[kBeadCount] = {};
    lv_timer_t *spin_timer = nullptr;
    int diameter_px = 356;
    int angle_deg = 270;
    bool spinning = false;
    bool fast_spin = false;
    bool progress_mode = false;
    int progress_pct = -1;
    uint32_t color_override = 0;

    void attach(lv_obj_t *parent, int diameter = 356, int width = 3);
    void restyle();
    void start_spin(bool fast = false);
    void stop_spin();
    void set_progress(int pct, uint32_t color_override_hex = 0);
    void destroy();

private:
    void position_beads();
};

/* Solid kinetic audio equalizer (5-bar main Music hero or 3-bar mini MinusOne/Notifications). */
struct KineticEq {
    static constexpr int kMaxBars = 5;
    lv_obj_t *wrap = nullptr;
    lv_obj_t *bars[kMaxBars] = {};
    int count = 5;
    int bar_w = 12;
    int gap = 9;
    int max_h = 52;
    bool active = false;

    void create(lv_obj_t *parent, int bar_count = 5, int bar_width = 12,
                int bar_gap = 9, int max_height = 52);
    void restyle();
    void set_playing(bool playing);
    void stop();
    void destroy();
};

/* Sleek seekable media progress slider (Notifications Music Card / Video / Music). */
void style_seek_slider(lv_obj_t *slider, uint32_t fill_hex);

} // namespace watch_ui
