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

bool animate_progress(lv_obj_t *target, void *context, int from, int to, uint32_t duration,
                      lv_anim_custom_exec_cb_t step, lv_anim_completed_cb_t done)
{
    lv_anim_delete(target, nullptr);
    lv_anim_t motion;
    lv_anim_init(&motion);
    lv_anim_set_var(&motion, target);
    lv_anim_set_user_data(&motion, context);
    lv_anim_set_values(&motion, from, to);
    lv_anim_set_duration(&motion, duration);
    lv_anim_set_path_cb(&motion, lv_anim_path_ease_out);
    lv_anim_set_custom_exec_cb(&motion, step);
    lv_anim_set_completed_cb(&motion, done);
    return lv_anim_start(&motion) != nullptr;
}

void position_card_reveal(lv_obj_t *clip, const lv_area_t &origin, int radius,
                          int progress, lv_obj_t *content)
{
    constexpr int edge = round_ui::kScreenSize;
    const auto lerp = [progress](int from, int to) { return from + (to - from) * progress / 256; };
    const int x = lerp(origin.x1, 0);
    const int y = lerp(origin.y1, 0);
    lv_obj_set_pos(clip, x, y);
    lv_obj_set_size(clip, lerp(origin.x2 + 1, edge) - x, lerp(origin.y2 + 1, edge) - y);
    // Keep a curved leading edge while the sheet grows. At full size the LCD clips the corners.
    lv_obj_set_style_radius(clip, progress < 256 ? lerp(radius, edge / 2) : 0, 0);
    if (content) lv_obj_set_pos(content, -x, -y);
}

void position_disc_reveal(lv_obj_t *disc, const lv_area_t &origin, int progress)
{
    constexpr int center = round_ui::kScreenSize / 2;
    const int start_x = (origin.x1 + origin.x2 + 1) / 2;
    const int start_y = (origin.y1 + origin.y2 + 1) / 2;
    const int seed = std::clamp<int>(std::min(lv_area_get_width(&origin), lv_area_get_height(&origin)), 20, 72);
    const int diameter = seed + (round_ui::kScreenSize + 16 - seed) * progress / 256;
    const int x = start_x + (center - start_x) * progress / 256;
    const int y = start_y + (center - start_y) * progress / 256;
    lv_obj_set_size(disc, diameter, diameter);
    lv_obj_set_pos(disc, x - diameter / 2, y - diameter / 2);
}

void animate_tap(lv_obj_t *target)
{
    if (!target || !lv_obj_has_flag(target, LV_OBJ_FLAG_CLICKABLE) ||
        lv_obj_has_state(target, LV_STATE_DISABLED)) return;
    const auto width = lv_obj_get_width(target);
    const auto height = lv_obj_get_height(target);
    if (width < 20 || height < 18 || width > 260 || height > 120 ||
        (!lv_obj_check_type(target, &lv_button_class) && lv_obj_get_event_count(target) == 0) ||
        lv_obj_get_style_transform_width(target, LV_PART_MAIN) != 0) return;

    lv_anim_t motion;
    lv_anim_init(&motion);
    lv_anim_set_var(&motion, target);
    lv_anim_set_duration(&motion, 100);
    lv_anim_set_values(&motion, -2, 0);
    lv_anim_set_path_cb(&motion, lv_anim_path_ease_out);
    lv_anim_set_exec_cb(&motion, [](void *object, int32_t pixels) {
        lv_obj_set_style_transform_width(static_cast<lv_obj_t *>(object), pixels, 0);
    });
    lv_anim_start(&motion);
}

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
