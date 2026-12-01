/*
 * SPDX-FileCopyrightText: 2026 Espressif Systems (Shanghai) CO LTD
 *
 * SPDX-License-Identifier: CC0-1.0
 */
#pragma once

#include "lvgl.h"

namespace watch_ui {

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
