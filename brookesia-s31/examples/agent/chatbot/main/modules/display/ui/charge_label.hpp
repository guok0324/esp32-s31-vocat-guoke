// SPDX-License-Identifier: CC0-1.0
#pragma once
#include <cstdio>
#include <cstring>
#include <memory>
#include <new>
#include "lvgl.h"
#include "brookesia/expression_emote/island.hpp"

namespace watch_ui {
// Called from LVGL, never from the battery polling or GFX worker. Copy
// coverage immediately since the glyph cache can evict the next character.
inline auto make_charge_label(const lv_font_t &font, int percent, bool full)
{
    using Label = esp_brookesia::expression::island::ChargeLabel;
    auto out = std::unique_ptr<Label>(new (std::nothrow) Label{});
    if (!out || percent < 0 || percent > 100) return std::unique_ptr<Label>{};
    out->full = full;
    auto *scratch = lv_draw_buf_create(24, 24, LV_COLOR_FORMAT_A8, LV_STRIDE_AUTO);
    if (!scratch) return std::unique_ptr<Label>{};
    auto draw = [&](uint32_t cp, int &x, bool rtl) {
        lv_font_glyph_dsc_t glyph{};
        if (!lv_font_get_glyph_dsc(&font, &glyph, cp, 0) || glyph.is_placeholder ||
            !glyph.box_w || !glyph.box_h || glyph.box_w > 24 || glyph.box_h > 24) return false;
        if (rtl) x -= glyph.adv_w;
        const int x0 = x + glyph.ofs_x;
        const int y0 = 19 - glyph.box_h - glyph.ofs_y;
        if (!rtl) x += glyph.adv_w;
        if (x0 < 0 || x0 + glyph.box_w > Label::width || y0 < 0 || y0 + glyph.box_h > Label::height ||
            !lv_draw_buf_reshape(scratch, LV_COLOR_FORMAT_A8, glyph.box_w, glyph.box_h, LV_STRIDE_AUTO)) return false;
        const auto *buf = static_cast<const lv_draw_buf_t *>(lv_font_get_glyph_bitmap(&glyph, scratch));
        if (buf) {
            for (unsigned row = 0; row < glyph.box_h; ++row) {
                std::memcpy(&out->pixels[y0 + row][x0], buf->data + row * buf->header.stride, glyph.box_w);
            }
        }
        lv_font_glyph_release_draw_data(&glyph);
        return buf != nullptr;
    };
    char pct[8];
    const int count = std::snprintf(pct, sizeof(pct), "%d%%", percent);
    int left = 0, right = Label::width;
    bool ok = true;
    for (auto *p = full ? U"电量已满" : U"正在充电"; *p && ok; ++p) ok = draw(*p, left, false);
    for (int j = count - 1; j >= 0 && ok; --j) ok = draw(pct[j], right, true);
    lv_draw_buf_destroy(scratch);
    if (!ok || left + 8 > right) out.reset();
    return out;
}
} // namespace watch_ui
