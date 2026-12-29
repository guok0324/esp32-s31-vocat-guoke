/*
 * SPDX-FileCopyrightText: 2026 Espressif Systems (Shanghai) CO LTD
 *
 * SPDX-License-Identifier: CC0-1.0
 */
#include "ui_widgets.hpp"
#include "src/core/lv_obj_event_private.h"

extern lv_font_t font_ui_14;

namespace watch_ui {

void set_scroll_column(lv_obj_t *list, int viewport, int content, int height)
{
    lv_obj_set_size(list, content, height);
    lv_obj_set_ext_click_area(list, (viewport - content) / 2);
    lv_obj_add_flag(list, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_add_flag(list, LV_OBJ_FLAG_ADV_HITTEST);
    lv_obj_add_event_cb(list, [](lv_event_t *event) {
        auto *test = lv_event_get_hit_test_info(event);
        if (!test || !test->point) return;
        auto *obj = static_cast<lv_obj_t *>(lv_event_get_current_target(event));
        lv_area_t bounds;
        lv_obj_get_coords(obj, &bounds);
        // The extra area only covers left/right gutters, never header or footer.
        test->res = test->res && test->point->y >= bounds.y1 && test->point->y <= bounds.y2;
    }, LV_EVENT_HIT_TEST, nullptr);
}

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

void apply_solid_accent_card(lv_obj_t *obj, bool use_alt, int radius_override)
{
    if (!obj) return;
    const auto &t = theme();
    const uint32_t fill = use_alt ? t.accent_alt : t.accent;
    lv_obj_set_style_bg_grad_dir(obj, LV_GRAD_DIR_NONE, 0);
    lv_obj_set_style_bg_color(obj, lv_col(fill), 0);
    lv_obj_set_style_bg_opa(obj, LV_OPA_COVER, 0);
    lv_obj_set_style_bg_opa(obj, LV_OPA_80, LV_STATE_PRESSED);
    lv_obj_set_style_radius(obj, radius_override >= 0 ? radius_override : t.card_radius, 0);
    lv_obj_set_style_border_width(obj, 0, 0);
    lv_obj_set_style_shadow_width(obj, 0, 0);
}

lv_obj_t *create_accent_stripe(lv_obj_t *parent, int height, uint32_t color_hex, int x)
{
    lv_obj_t *bar = lv_obj_create(parent);
    lv_obj_remove_style_all(bar);
    lv_obj_set_size(bar, 4, height);
    lv_obj_set_style_radius(bar, 2, 0);
    lv_obj_set_style_bg_color(bar, lv_col(color_hex), 0);
    lv_obj_set_style_bg_opa(bar, LV_OPA_COVER, 0);
    lv_obj_align(bar, LV_ALIGN_LEFT_MID, x, 0);
    lv_obj_remove_flag(bar, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_remove_flag(bar, LV_OBJ_FLAG_SCROLLABLE);
    return bar;
}

lv_obj_t *create_solid_pill(lv_obj_t *parent, const char *text, uint32_t bg_hex, uint32_t fg_hex,
                            int w, int h, lv_obj_t **label_out)
{
    lv_obj_t *pill = lv_obj_create(parent);
    lv_obj_remove_style_all(pill);
    lv_obj_set_size(pill, w, h);
    lv_obj_set_style_radius(pill, LV_RADIUS_CIRCLE, 0);
    lv_obj_set_style_bg_color(pill, lv_col(bg_hex), 0);
    lv_obj_set_style_bg_opa(pill, LV_OPA_COVER, 0);
    lv_obj_set_style_bg_opa(pill, LV_OPA_80, LV_STATE_PRESSED);
    lv_obj_set_style_border_width(pill, 0, 0);
    lv_obj_remove_flag(pill, LV_OBJ_FLAG_SCROLLABLE);

    lv_obj_t *lbl = lv_label_create(pill);
    lv_obj_set_style_text_font(lbl, &font_ui_14, 0);
    lv_obj_set_style_text_color(lbl, lv_col(fg_hex), 0);
    lv_label_set_text(lbl, text ? text : "");
    lv_obj_center(lbl);
    if (label_out) *label_out = lbl;
    return pill;
}

namespace {

constexpr int kEqRestPct[] = {44, 30, 38, 32, 48};

void eq_height_exec_cb(void *var, int32_t v)
{
    auto *bar = static_cast<lv_obj_t *>(var);
    if (lv_obj_get_style_height(bar, LV_PART_MAIN) != v) lv_obj_set_height(bar, v);
}

int32_t eq_height_sampled_path(const lv_anim_t *anim)
{
    // Sample the decorative bars at about 30 Hz without slowing down touch or transitions.
    constexpr int32_t kSampleMs = 33;
    lv_anim_t sample = *anim;
    if (sample.act_time < sample.duration) sample.act_time -= sample.act_time % kSampleMs;
    return lv_anim_path_ease_in_out(&sample);
}

} // namespace

void OrbitalRing::attach(lv_obj_t *parent, int diameter, int width)
{
    destroy();
    if (!parent) return;

    /* Hug the outer 360px circular glass bezel so interior cards never collide with the ring */
    const int diameter_px = (diameter < 356) ? 356 : diameter;
    const int track_w = (width > 3) ? 3 : 2;

    arc = lv_arc_create(parent);
    lv_obj_remove_style_all(arc);
    lv_obj_set_size(arc, diameter_px, diameter_px);
    lv_obj_center(arc);
    lv_arc_set_mode(arc, LV_ARC_MODE_NORMAL);
    lv_arc_set_bg_angles(arc, 0, 360);
    lv_arc_set_rotation(arc, 270);
    lv_arc_set_angles(arc, 0, 1);
    lv_obj_set_style_arc_width(arc, track_w, LV_PART_MAIN);
    lv_obj_set_style_arc_width(arc, width, LV_PART_INDICATOR);
    lv_obj_set_style_arc_rounded(arc, true, LV_PART_INDICATOR);
    lv_obj_set_style_bg_opa(arc, LV_OPA_TRANSP, LV_PART_KNOB);
    lv_obj_set_style_pad_all(arc, 0, LV_PART_KNOB);
    lv_obj_remove_flag(arc, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_remove_flag(arc, LV_OBJ_FLAG_SCROLLABLE);

    restyle();
}

void OrbitalRing::restyle()
{
    if (!arc) return;
    const auto &t = theme();
    lv_obj_set_style_arc_color(arc, lv_col(t.rim), LV_PART_MAIN);
    lv_obj_set_style_arc_opa(arc, LV_OPA_40, LV_PART_MAIN);
    const uint32_t ind = color_override ? color_override : t.accent;
    lv_obj_set_style_arc_color(arc, lv_col(ind), LV_PART_INDICATOR);
    lv_obj_set_style_arc_opa(arc, progress_pct >= 0 ? LV_OPA_COVER : LV_OPA_TRANSP, LV_PART_INDICATOR);
}

void OrbitalRing::set_progress(int pct, uint32_t color_override_hex)
{
    if (!arc) return;
    if (pct < 0) pct = 0;
    if (pct > 100) pct = 100;
    if (progress_pct == pct && color_override == color_override_hex) {
        return;
    }
    progress_pct = pct;
    color_override = color_override_hex;
    lv_arc_set_rotation(arc, 270);
    const int deg = (pct * 360) / 100;
    lv_arc_set_angles(arc, 0, deg > 0 ? deg : 1);
    restyle();
}

void OrbitalRing::destroy()
{
    arc = nullptr;
    progress_pct = -1;
    color_override = 0;
}

void KineticEq::create(lv_obj_t *parent, int bar_count, int bar_width, int bar_gap, int max_height)
{
    destroy();
    if (!parent) return;
    count = bar_count < 1 ? 1 : (bar_count > kMaxBars ? kMaxBars : bar_count);
    bar_w = bar_width;
    gap = bar_gap;
    max_h = max_height;

    const int total_w = count * bar_w + (count - 1) * gap;
    wrap = lv_obj_create(parent);
    lv_obj_remove_style_all(wrap);
    lv_obj_set_size(wrap, total_w, max_h);
    lv_obj_remove_flag(wrap, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_remove_flag(wrap, LV_OBJ_FLAG_SCROLLABLE);

    for (int i = 0; i < count; ++i) {
        bars[i] = lv_obj_create(wrap);
        lv_obj_remove_style_all(bars[i]);
        const int rest_h = (max_h * kEqRestPct[i]) / 100;
        lv_obj_set_size(bars[i], bar_w, rest_h < 4 ? 4 : rest_h);
        lv_obj_set_style_radius(bars[i], bar_w / 2, 0);
        lv_obj_set_style_bg_opa(bars[i], LV_OPA_COVER, 0);
        lv_obj_align(bars[i], LV_ALIGN_BOTTOM_LEFT, i * (bar_w + gap), 0);
        lv_obj_remove_flag(bars[i], LV_OBJ_FLAG_CLICKABLE);
        lv_obj_remove_flag(bars[i], LV_OBJ_FLAG_SCROLLABLE);
    }
    restyle();
}

void KineticEq::restyle()
{
    const auto &t = theme();
    const int mid = count / 2;
    for (int i = 0; i < count; ++i) {
        if (!bars[i]) continue;
        const uint32_t c = (i == mid) ? t.accent_alt : t.accent;
        lv_obj_set_style_bg_color(bars[i], lv_col(c), 0);
        lv_obj_set_style_bg_opa(bars[i], active ? LV_OPA_COVER : LV_OPA_60, 0);
    }
}

void KineticEq::set_playing(bool playing)
{
    if (!wrap) return;
    if (active) {
        if (paused == !playing) return;
        paused = !playing;
        for (int i = 0; i < count; ++i) {
            auto *anim = lv_anim_get(bars[i], eq_height_exec_cb);
            if (!anim) continue;
            if (paused) lv_anim_pause(anim);
            else lv_anim_resume(anim);
        }
        return;
    }
    if (!playing) return;
    active = true;
    restyle();

    static constexpr int kLowPct[kMaxBars]  = {26, 20, 22, 24, 28};
    static constexpr int kHighPct[kMaxBars] = {82, 58, 96, 68, 90};
    static constexpr uint32_t kDurMs[kMaxBars]   = {460, 390, 520, 420, 490};
    static constexpr uint32_t kDelayMs[kMaxBars] = {0, 120, 230, 340, 80};
    for (int i = 0; i < count; ++i) {
        if (!bars[i]) continue;
        int lo = (max_h * kLowPct[i % kMaxBars]) / 100;
        int hi = (max_h * kHighPct[i % kMaxBars]) / 100;
        if (lo < 4) lo = 4;
        if (hi < lo + 4) hi = lo + 4;
        lv_anim_t a;
        lv_anim_init(&a);
        lv_anim_set_var(&a, bars[i]);
        lv_anim_set_exec_cb(&a, eq_height_exec_cb);
        lv_anim_set_values(&a, lo, hi);
        lv_anim_set_time(&a, kDurMs[i % kMaxBars]);
        lv_anim_set_playback_time(&a, kDurMs[i % kMaxBars]);
        lv_anim_set_delay(&a, kDelayMs[i % kMaxBars]);
        lv_anim_set_repeat_count(&a, LV_ANIM_REPEAT_INFINITE);
        lv_anim_set_path_cb(&a, eq_height_sampled_path);
        lv_anim_start(&a);
    }
}

void KineticEq::stop()
{
    if (!active) return;
    for (int i = 0; i < count; ++i) {
        if (bars[i]) {
            lv_anim_delete(bars[i], eq_height_exec_cb);
            const int rest_h = (max_h * kEqRestPct[i]) / 100;
            eq_height_exec_cb(bars[i], rest_h < 4 ? 4 : rest_h);
        }
    }
    active = false;
    paused = false;
    restyle();
}

void KineticEq::destroy()
{
    stop();
    wrap = nullptr;
    for (int i = 0; i < kMaxBars; ++i) {
        bars[i] = nullptr;
    }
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
