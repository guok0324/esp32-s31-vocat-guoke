/*
 * SPDX-FileCopyrightText: 2026 Espressif Systems (Shanghai) CO LTD
 *
 * SPDX-License-Identifier: CC0-1.0
 */
#include "ui_transition.hpp"

#include <algorithm>
#include "ui_theme.hpp"
#include "modules/display/screens/common.hpp"

namespace watch_ui {

void apply_round_dial_drag(lv_obj_t *panel, lv_obj_t *bg_emote, DragAxis axis, int offset)
{
    if (!panel) return;
    const int kSize = round_ui::kScreenSize;
    const bool in_flight = (offset != 0 && offset != kSize && offset != -kSize);

    /* Fast native curved dial edge WITHOUT clip_corner=true!
     * In LVGL 9 SW renderer, clip_corner on a 360x360 parent forces a full-screen
     * ARGB8888 offscreen render layer (~15 FPS). Keeping clip_corner=false lets LVGL
     * draw the circular panel background + 2px curved bezel rim natively in RGB565
     * (zero offscreen layer, 55-75 FPS!) while all children stay inside R_safe=172. */
    const int32_t want_rad = in_flight ? LV_RADIUS_CIRCLE : 0;
    if (lv_obj_get_style_radius(panel, LV_PART_MAIN) != want_rad) {
        lv_obj_set_style_radius(panel, want_rad, LV_PART_MAIN);
    }

    const int32_t want_bw = in_flight ? 2 : 0;
    if (lv_obj_get_style_border_width(panel, LV_PART_MAIN) != want_bw) {
        lv_obj_set_style_border_width(panel, want_bw, LV_PART_MAIN);
        if (in_flight) {
            lv_obj_set_style_border_color(panel, lv_col(theme().rim), LV_PART_MAIN);
            lv_obj_set_style_border_opa(panel, LV_OPA_COVER, LV_PART_MAIN);
        }
    }

    /* Smooth 1/4 Emote parallax glide in the exact drag direction (zero clip_corner
     * offscreen layer overhead; resets cleanly to (0,0) at offset==+-360 for seamless handoff). */
    if (axis == DragAxis::Horizontal) {
        lv_obj_set_x(panel, offset);
        if (bg_emote && !lv_obj_has_flag(bg_emote, LV_OBJ_FLAG_HIDDEN)) {
            int px = 0;
            if (in_flight) {
                px = (offset > 0) ? -((kSize - offset) / 4) : ((kSize + offset) / 4);
            }
            if (lv_obj_get_style_x(bg_emote, LV_PART_MAIN) != px) {
                lv_obj_set_x(bg_emote, px);
            }
            if (lv_obj_get_style_y(bg_emote, LV_PART_MAIN) != 0) {
                lv_obj_set_y(bg_emote, 0);
            }
        }
    } else {
        lv_obj_set_y(panel, offset);
        if (bg_emote && !lv_obj_has_flag(bg_emote, LV_OBJ_FLAG_HIDDEN)) {
            int py = 0;
            if (in_flight) {
                py = (offset > 0) ? -((kSize - offset) / 4) : ((kSize + offset) / 4);
            }
            if (lv_obj_get_style_x(bg_emote, LV_PART_MAIN) != 0) {
                lv_obj_set_x(bg_emote, 0);
            }
            if (lv_obj_get_style_y(bg_emote, LV_PART_MAIN) != py) {
                lv_obj_set_y(bg_emote, py);
            }
        }
    }
}

void reset_round_dial_drag(lv_obj_t *panel, lv_obj_t *bg_emote)
{
    if (panel) {
        if (lv_obj_get_style_radius(panel, LV_PART_MAIN) != 0) {
            lv_obj_set_style_radius(panel, 0, LV_PART_MAIN);
        }
        if (lv_obj_get_style_border_width(panel, LV_PART_MAIN) != 0) {
            lv_obj_set_style_border_width(panel, 0, LV_PART_MAIN);
        }
    }
    if (bg_emote && (lv_obj_get_style_x(bg_emote, LV_PART_MAIN) != 0 ||
                     lv_obj_get_style_y(bg_emote, LV_PART_MAIN) != 0)) {
        lv_obj_set_pos(bg_emote, 0, 0);
    }
}

} // namespace watch_ui
