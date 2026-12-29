/*
 * SPDX-FileCopyrightText: 2026 Espressif Systems (Shanghai) CO LTD
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#pragma once

#include "gfx.h"

#ifdef __cplusplus
extern "C" {
#endif

/* Call with the GFX render lock held. */
void brookesia_gfx_refresh_island(gfx_disp_t *display);
void brookesia_gfx_start_island_text(gfx_obj_t *label, bool music);
int32_t brookesia_gfx_measure_label_text(gfx_obj_t *label, const char *text);
int32_t brookesia_gfx_label_view_width(gfx_obj_t *label);
void brookesia_gfx_start_island_marquee(gfx_obj_t *label, int32_t period_px);
void brookesia_gfx_set_animation_timers_paused(gfx_handle_t gfx, const gfx_obj_t *const *objects,
                                              size_t count, bool paused);

#ifdef __cplusplus
}
#endif
