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

#include "core/display/gfx_refr_priv.h"
#include "widget/label/gfx_draw_label_priv.h"

void brookesia_gfx_refresh_island(gfx_disp_t *display)
{
    const gfx_area_t rect = {66, 42, 293, 86};
    gfx_invalidate_area_disp(display, &rect);
}

// Use the label's own timer. GFX resets it after measuring the new text and
// leaves it asleep for a short line. Never run a second ticker or queue a
// stale scroll against a newly displayed lyric.
static void island_text_tick(void *arg, bool once)
{
    gfx_obj_t *obj = arg;
    gfx_label_t *label = obj->src;
    if (!label || !label->scroll.scrolling || label->text.long_mode != GFX_LABEL_LONG_SCROLL ||
        label->render.offset != label->scroll.offset) return;
    const int end = label->text.text_width - obj->geometry.width;
    if (end <= 0) return;
    const int next = label->scroll.offset + label->scroll.step;
    // Leave scrolling true so the renderer holds the final glyphs at the
    // right edge. An identical packet must not restart the line.
    if (once && label->scroll.offset >= end) return;
    label->scroll.offset = label->scroll.offset >= end ? 0 : (next < end ? next : end);
    if (once && label->scroll.offset == end) {
        gfx_timer_pause(label->scroll.timer);
    } else {
        gfx_timer_set_period(label->scroll.timer, label->scroll.offset == end ? 1150 :
                             label->scroll.offset == 0 ? 850 : label->scroll.speed);
    }
    gfx_obj_invalidate(obj);
}

static void island_music_tick(void *arg) { island_text_tick(arg, true); }
static void island_notice_tick(void *arg) { island_text_tick(arg, false); }

void brookesia_gfx_start_island_text(gfx_obj_t *obj, bool music)
{
    if (!obj || obj->type != GFX_OBJ_TYPE_LABEL) return;
    gfx_label_t *label = obj->src;
    if (!label || !label->scroll.timer || label->text.long_mode != GFX_LABEL_LONG_SCROLL) return;
    gfx_timer_t *timer = label->scroll.timer;
    if (timer->user_data != obj) return;
    timer->timer_cb = music ? island_music_tick : island_notice_tick;
    label->scroll.offset = label->render.offset = 0;
    label->scroll.step = music ? 3 : 2;
    label->scroll.speed = music ? 30 : 40;
    gfx_timer_set_period(timer, music ? 450 : 950);
    gfx_timer_reset(timer);
    // A long line can follow another without a change in scroll mode.
    if (label->scroll.scrolling) gfx_timer_resume(timer);
}

static int32_t s_island_marquee_period = 0;

static void island_marquee_tick(void *arg)
{
    gfx_obj_t *obj = arg;
    gfx_label_t *label = obj->src;
    if (!label || !label->scroll.scrolling || label->text.long_mode != GFX_LABEL_LONG_SCROLL ||
        label->render.offset != label->scroll.offset) return;
    const int32_t period = s_island_marquee_period;
    if (period <= 0 || label->text.text_width <= obj->geometry.width) return;
    int32_t next = label->scroll.offset + label->scroll.step;
    if (next >= period) next -= period;
    label->scroll.offset = next;
    gfx_timer_set_period(label->scroll.timer, label->scroll.speed);
    gfx_obj_invalidate(obj);
}

void brookesia_gfx_start_island_marquee(gfx_obj_t *obj, int32_t period_px)
{
    if (!obj || obj->type != GFX_OBJ_TYPE_LABEL) return;
    gfx_label_t *label = obj->src;
    if (!label || !label->scroll.timer || label->text.long_mode != GFX_LABEL_LONG_SCROLL) return;
    gfx_timer_t *timer = label->scroll.timer;
    if (timer->user_data != obj) return;
    s_island_marquee_period = period_px;
    timer->timer_cb = island_marquee_tick;
    label->scroll.offset = label->render.offset = 0;
    label->scroll.step = 2;
    label->scroll.speed = 28;
    gfx_timer_set_period(timer, 450);
    gfx_timer_reset(timer);
    if (label->scroll.scrolling && period_px > 0) gfx_timer_resume(timer);
    else gfx_timer_pause(timer);
}

int32_t brookesia_gfx_label_view_width(gfx_obj_t *obj)
{
    if (!obj || obj->type != GFX_OBJ_TYPE_LABEL) return 0;
    return obj->geometry.width;
}

static int vocat_utf8_next(const char **cursor, uint32_t *unicode)
{
    const unsigned char *s = (const unsigned char *)(*cursor);
    if (!s || !*s) return 0;
    if (s[0] < 0x80) {
        *unicode = s[0];
        *cursor += 1;
        return 1;
    }
    if ((s[0] & 0xE0) == 0xC0 && (s[1] & 0xC0) == 0x80) {
        *unicode = ((uint32_t)(s[0] & 0x1F) << 6) | (uint32_t)(s[1] & 0x3F);
        *cursor += 2;
        return 2;
    }
    if ((s[0] & 0xF0) == 0xE0 && (s[1] & 0xC0) == 0x80 && (s[2] & 0xC0) == 0x80) {
        *unicode = ((uint32_t)(s[0] & 0x0F) << 12) | ((uint32_t)(s[1] & 0x3F) << 6) | (uint32_t)(s[2] & 0x3F);
        *cursor += 3;
        return 3;
    }
    if ((s[0] & 0xF8) == 0xF0 && (s[1] & 0xC0) == 0x80 && (s[2] & 0xC0) == 0x80 && (s[3] & 0xC0) == 0x80) {
        *unicode = ((uint32_t)(s[0] & 0x07) << 18) | ((uint32_t)(s[1] & 0x3F) << 12) |
                   ((uint32_t)(s[2] & 0x3F) << 6) | (uint32_t)(s[3] & 0x3F);
        *cursor += 4;
        return 4;
    }
    *unicode = s[0];
    *cursor += 1;
    return 1;
}

int32_t brookesia_gfx_measure_label_text(gfx_obj_t *obj, const char *text)
{
    if (!obj || obj->type != GFX_OBJ_TYPE_LABEL || !text || !*text) return 0;
    gfx_label_t *label = obj->src;
    if (!label || !label->font.handle) return 0;
    gfx_font_handle_t font = label->font.handle;
    if (!font->get_glyph_dsc || !font->get_advance_width) return 0;
    int32_t width = 0;
    const char *p = text;
    while (*p) {
        if (*p == '\n') break;
        uint32_t cp = 0;
        if (vocat_utf8_next(&p, &cp) == 0) break;
        gfx_glyph_dsc_t dsc;
        if (font->get_glyph_dsc(font, &dsc, cp, 0)) {
            width += font->get_advance_width(font, &dsc);
        }
    }
    return width;
}
