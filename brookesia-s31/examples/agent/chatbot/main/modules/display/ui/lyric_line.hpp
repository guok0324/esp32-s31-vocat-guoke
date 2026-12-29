// SPDX-License-Identifier: CC0-1.0
#pragma once

#include <algorithm>
#include <cstring>
#include "lvgl.h"

namespace watch_ui {

// Keep the hit box fixed. Only the text moves, clipped by the viewport.
// LV_LABEL_LONG_SCROLL reverses at the end even with a repeat count of 1.
inline lv_obj_t *create_lyric_line(lv_obj_t *parent, int width, const lv_font_t *font)
{
    auto *box = lv_obj_create(parent);
    lv_obj_remove_style_all(box);
    lv_obj_set_size(box, width, lv_font_get_line_height(font));
    lv_obj_remove_flag(box, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_remove_flag(box, LV_OBJ_FLAG_CLICKABLE);
    auto *text = lv_label_create(box);
    lv_obj_remove_style_all(text);
    lv_obj_set_style_text_font(text, font, 0);
    lv_obj_remove_flag(text, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_remove_flag(text, LV_OBJ_FLAG_SCROLLABLE);
    lv_label_set_long_mode(text, LV_LABEL_LONG_CLIP);
    lv_label_set_text(text, "");
    return box;
}

inline void move_lyric(void *target, int32_t offset)
{
    lv_obj_set_x(static_cast<lv_obj_t *>(target), offset);
}

inline void set_lyric_line(lv_obj_t *box, const char *line, bool centered, uint32_t line_duration_ms = 0)
{
    auto *text = lv_obj_get_child(box, 0);
    if (std::strcmp(lv_label_get_text(text), line) == 0) return;
    lv_anim_delete(text, move_lyric);
    lv_label_set_text(text, line);
    const int width = lv_obj_get_style_width(box, LV_PART_MAIN);
    lv_point_t size{};
    lv_text_get_size(&size, line, lv_obj_get_style_text_font(text, LV_PART_MAIN),
                     lv_obj_get_style_text_letter_space(text, LV_PART_MAIN), 0,
                     LV_COORD_MAX, LV_TEXT_FLAG_EXPAND);
    const int overflow = size.x - width;
    lv_obj_set_width(text, std::max(1, int(size.x)));
    lv_obj_set_x(text, centered && overflow < 0 ? -overflow / 2 : 0);
    if (overflow <= 0) return;

    constexpr uint32_t kStartHoldMs = 420;
    constexpr uint32_t kEndHoldMs = 480;
    uint32_t duration_ms = std::max<uint32_t>(140, static_cast<uint32_t>(overflow) * 14u);
    if (line_duration_ms > kStartHoldMs + kEndHoldMs + 150) {
        const uint32_t budget_ms = line_duration_ms - (kStartHoldMs + kEndHoldMs);
        duration_ms = std::min(duration_ms, std::max<uint32_t>(180, budget_ms));
    }
    duration_ms = std::clamp<uint32_t>(duration_ms, 140, 4200);

    lv_anim_t scroll;
    lv_anim_init(&scroll);
    lv_anim_set_var(&scroll, text);
    lv_anim_set_values(&scroll, 0, -overflow);
    lv_anim_set_exec_cb(&scroll, move_lyric);
    lv_anim_set_delay(&scroll, kStartHoldMs);
    lv_anim_set_duration(&scroll, duration_ms);
    lv_anim_start(&scroll);
}

} // namespace watch_ui
