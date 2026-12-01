/*
 * SPDX-FileCopyrightText: 2026 Espressif Systems (Shanghai) CO LTD
 *
 * SPDX-License-Identifier: CC0-1.0
 */
#include "ui_widgets.hpp"

extern lv_font_t font_ui_14;

namespace watch_ui {

void apply_screen_bg(lv_obj_t *obj)
{
    if (!obj) return;
    const auto &t = theme();
    lv_obj_set_style_bg_grad_dir(obj, LV_GRAD_DIR_NONE, 0);
    lv_obj_set_style_bg_color(obj, lv_col(t.bg), 0);
    lv_obj_set_style_bg_opa(obj, LV_OPA_COVER, 0);
}

void apply_theme_card(lv_obj_t *obj, bool elevated, int radius_override)
{
    if (!obj) return;
    const auto &t = theme();
    lv_obj_set_style_bg_grad_dir(obj, LV_GRAD_DIR_NONE, 0);
    lv_obj_set_style_bg_color(obj, lv_col(elevated ? t.surface_hi : t.surface), 0);
    lv_obj_set_style_bg_opa(obj, LV_OPA_COVER, 0);
    lv_obj_set_style_radius(obj, radius_override >= 0 ? radius_override : t.card_radius, 0);
    lv_obj_set_style_border_width(obj, t.card_border_w, 0);
    if (t.card_border_w > 0) {
        lv_obj_set_style_border_color(obj, lv_col(t.card_border_col), 0);
        lv_obj_set_style_border_opa(obj, LV_OPA_COVER, 0);
    }
    lv_obj_set_style_shadow_width(obj, 0, 0);
}

void apply_theme_press(lv_obj_t *obj)
{
    if (!obj) return;
    lv_obj_set_style_bg_color(obj, lv_col(theme().surface_press), LV_STATE_PRESSED);
}

void apply_circle_button(lv_obj_t *obj, uint32_t bg_hex, uint32_t pressed_hex)
{
    if (!obj) return;
    const auto &t = theme();
    lv_obj_set_style_bg_grad_dir(obj, LV_GRAD_DIR_NONE, 0);
    lv_obj_set_style_bg_color(obj, lv_col(bg_hex), 0);
    lv_obj_set_style_bg_opa(obj, LV_OPA_COVER, 0);
    lv_obj_set_style_bg_color(obj, lv_col(pressed_hex ? pressed_hex : t.surface_press), LV_STATE_PRESSED);
    lv_obj_set_style_radius(obj, LV_RADIUS_CIRCLE, 0);
    lv_obj_set_style_border_width(obj, 0, 0);
    lv_obj_set_style_shadow_width(obj, 0, 0);
}

lv_obj_t *create_grab_bar(lv_obj_t *parent, int y)
{
    lv_obj_t *bar = lv_obj_create(parent);
    lv_obj_remove_style_all(bar);
    lv_obj_set_size(bar, 36, 4);
    lv_obj_set_style_radius(bar, 2, 0);
    lv_obj_set_style_bg_opa(bar, LV_OPA_COVER, 0);
    lv_obj_set_pos(bar, (360 - 36) / 2, y);
    lv_obj_remove_flag(bar, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_remove_flag(bar, LV_OBJ_FLAG_SCROLLABLE);
    restyle_grab_bar(bar);
    return bar;
}

void restyle_grab_bar(lv_obj_t *bar)
{
    if (!bar) return;
    lv_obj_set_style_bg_color(bar, lv_col(theme().rim), 0);
}

lv_obj_t *create_top_pill(lv_obj_t *parent, const char *text, int y, int w,
                          lv_obj_t **label_out, bool muted_text)
{
    lv_obj_t *pill = lv_obj_create(parent);
    lv_obj_remove_style_all(pill);
    lv_obj_set_size(pill, w, 28);
    lv_obj_set_pos(pill, (360 - w) / 2, y);
    lv_obj_remove_flag(pill, LV_OBJ_FLAG_SCROLLABLE);

    lv_obj_t *lbl = lv_label_create(pill);
    lv_obj_set_style_text_font(lbl, &font_ui_14, 0);
    lv_obj_set_width(lbl, w - 20);
    lv_label_set_long_mode(lbl, LV_LABEL_LONG_SCROLL_CIRCULAR);
    lv_obj_set_style_text_align(lbl, LV_TEXT_ALIGN_CENTER, 0);
    lv_label_set_text(lbl, text ? text : "");
    lv_obj_center(lbl);

    restyle_top_pill(pill, lbl, muted_text);
    if (label_out) *label_out = lbl;
    return pill;
}

void restyle_top_pill(lv_obj_t *pill, lv_obj_t *label, bool muted_text)
{
    const auto &t = theme();
    if (pill) {
        lv_obj_set_style_bg_color(pill, lv_col(t.surface), 0);
        lv_obj_set_style_bg_opa(pill, LV_OPA_COVER, 0);
        lv_obj_set_style_radius(pill, LV_RADIUS_CIRCLE, 0);
        lv_obj_set_style_border_width(pill, t.card_border_w, 0);
        if (t.card_border_w > 0) {
            lv_obj_set_style_border_color(pill, lv_col(t.card_border_col), 0);
        }
    }
    if (label) {
        lv_obj_set_style_text_color(label, lv_col(muted_text ? t.text_sub : t.text), 0);
    }
}

lv_obj_t *create_solid_icon_disc(lv_obj_t *parent, int diameter, uint32_t bg_hex,
                                 uint32_t fg_hex, const char *symbol, const lv_font_t *font,
                                 lv_obj_t **icon_out)
{
    lv_obj_t *disc = lv_obj_create(parent);
    lv_obj_remove_style_all(disc);
    lv_obj_set_size(disc, diameter, diameter);
    lv_obj_set_style_radius(disc, LV_RADIUS_CIRCLE, 0);
    lv_obj_set_style_bg_color(disc, lv_col(bg_hex), 0);
    lv_obj_set_style_bg_opa(disc, LV_OPA_COVER, 0);
    lv_obj_set_style_border_width(disc, 0, 0);
    lv_obj_remove_flag(disc, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_remove_flag(disc, LV_OBJ_FLAG_SCROLLABLE);

    lv_obj_t *ico = lv_label_create(disc);
    lv_obj_set_style_text_font(ico, font, 0);
    lv_obj_set_style_text_color(ico, lv_col(fg_hex), 0);
    lv_label_set_text(ico, symbol ? symbol : "");
    lv_obj_center(ico);
    if (icon_out) *icon_out = ico;
    return disc;
}

void style_capsule_slider(lv_obj_t *slider, uint32_t fill_hex)
{
    if (!slider) return;
    const auto &t = theme();
    lv_obj_set_style_bg_color(slider, lv_col(t.track), LV_PART_MAIN);
    lv_obj_set_style_bg_opa(slider, LV_OPA_COVER, LV_PART_MAIN);
    lv_obj_set_style_radius(slider, 26, LV_PART_MAIN);
    lv_obj_set_style_border_width(slider, t.card_border_w, LV_PART_MAIN);
    if (t.card_border_w > 0) {
        lv_obj_set_style_border_color(slider, lv_col(t.card_border_col), LV_PART_MAIN);
    }

    lv_obj_set_style_bg_color(slider, lv_col(fill_hex), LV_PART_INDICATOR);
    lv_obj_set_style_bg_opa(slider, LV_OPA_COVER, LV_PART_INDICATOR);
    lv_obj_set_style_radius(slider, 26, LV_PART_INDICATOR);

    lv_obj_set_style_bg_opa(slider, LV_OPA_TRANSP, LV_PART_KNOB);
    lv_obj_set_style_pad_all(slider, 0, LV_PART_KNOB);
}

void style_seek_slider(lv_obj_t *slider, uint32_t fill_hex)
{
    if (!slider) return;
    const auto &t = theme();
    lv_obj_set_style_bg_color(slider, lv_col(t.track), LV_PART_MAIN);
    lv_obj_set_style_bg_opa(slider, LV_OPA_COVER, LV_PART_MAIN);
    lv_obj_set_style_radius(slider, 4, LV_PART_MAIN);
    lv_obj_set_style_border_width(slider, 0, LV_PART_MAIN);

    lv_obj_set_style_bg_color(slider, lv_col(fill_hex), LV_PART_INDICATOR);
    lv_obj_set_style_bg_opa(slider, LV_OPA_COVER, LV_PART_INDICATOR);
    lv_obj_set_style_radius(slider, 4, LV_PART_INDICATOR);

    lv_obj_set_style_bg_color(slider, lv_color_white(), LV_PART_KNOB);
    lv_obj_set_style_bg_opa(slider, LV_OPA_COVER, LV_PART_KNOB);
    lv_obj_set_style_radius(slider, LV_RADIUS_CIRCLE, LV_PART_KNOB);
    lv_obj_set_style_pad_all(slider, 4, LV_PART_KNOB);
    lv_obj_set_style_shadow_width(slider, 0, LV_PART_KNOB);
}

} // namespace watch_ui
