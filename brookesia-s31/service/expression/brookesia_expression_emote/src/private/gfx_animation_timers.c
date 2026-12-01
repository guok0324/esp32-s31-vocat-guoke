/*
 * SPDX-FileCopyrightText: 2026 Espressif Systems (Shanghai) CO LTD
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include "private/gfx_animation_timers.h"
#include "core/runtime/gfx_core_priv.h"

void brookesia_gfx_set_animation_timers_paused(gfx_handle_t gfx, const gfx_obj_t *const *objects,
                                              size_t count, bool paused)
{
    const gfx_core_context_t *ctx = gfx;
    // GFX 3.0.5 creates one animation timer with its owning object as user data.
    for (gfx_timer_t *timer = ctx->timer_mgr.timer_list; timer != NULL; timer = timer->next) {
        for (size_t i = 0; i < count; ++i) {
            if (objects[i] == NULL || timer->user_data != objects[i]) {
                continue;
            }
            if (paused) {
                gfx_timer_pause(timer);
            } else if (!gfx_timer_is_running(timer)) {
                gfx_timer_resume(timer);
            }
            break;
        }
    }
}
