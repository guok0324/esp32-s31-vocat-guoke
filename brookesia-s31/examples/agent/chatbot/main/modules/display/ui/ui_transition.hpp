/*
 * SPDX-FileCopyrightText: 2026 Espressif Systems (Shanghai) CO LTD
 *
 * SPDX-License-Identifier: CC0-1.0
 */
#pragma once

#include "lvgl.h"

namespace watch_ui {

void animate_tap(lv_obj_t *target);

// A single LVGL animation drives all geometry in a short UI transition.
bool animate_progress(lv_obj_t *target, void *context, int from, int to, uint32_t duration,
                      lv_anim_custom_exec_cb_t step, lv_anim_completed_cb_t done);

void position_card_reveal(lv_obj_t *clip, const lv_area_t &origin, int radius,
                          int progress, lv_obj_t *content = nullptr);
void position_disc_reveal(lv_obj_t *disc, const lv_area_t &origin, int progress);

enum class DragAxis : uint8_t {
    Horizontal = 0, // MinusOne (-360..0) & Launcher (+360..0)
    Vertical   = 1, // Notifications (-360..0) & ControlCenter (+360..0)
};

/*
 * Flagship Round-Dial Follow-Drag Visual Decorator:
 * - While dragging (offset != 0): turns `panel` into a true R=180 circular watch
 *   dial (LV_RADIUS_CIRCLE) with a subtle 2px glass-edge rim and shifts the frozen
 *   Emote backdrop by ~1/4 parallax — completely eliminating the harsh straight
 *   vertical/horizontal guillotine line!
 * - When settled (offset == 0): restores radius=0, border_width=0, and resets Emote
 *   pos(0,0) so static viewing and in-page scrolling pay ZERO clipping overhead.
 */
void apply_round_dial_drag(lv_obj_t *panel, lv_obj_t *bg_emote, DragAxis axis, int offset);

/* Restores settled zero-overhead state cleanly (radius=0, border=0, bg at 0,0). */
void reset_round_dial_drag(lv_obj_t *panel, lv_obj_t *bg_emote);

} // namespace watch_ui
