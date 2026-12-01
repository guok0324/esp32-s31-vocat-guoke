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

/* Sleek seekable media progress slider (Notifications Music Card / Video / Music). */
void style_seek_slider(lv_obj_t *slider, uint32_t fill_hex);

} // namespace watch_ui
