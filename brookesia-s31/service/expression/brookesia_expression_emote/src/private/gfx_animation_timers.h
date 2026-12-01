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
void brookesia_gfx_set_animation_timers_paused(gfx_handle_t gfx, const gfx_obj_t *const *objects,
                                              size_t count, bool paused);

#ifdef __cplusplus
}
#endif
