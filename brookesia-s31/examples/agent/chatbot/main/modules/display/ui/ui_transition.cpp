/*
 * SPDX-FileCopyrightText: 2026 Espressif Systems (Shanghai) CO LTD
 *
 * SPDX-License-Identifier: CC0-1.0
 */
#include "ui_transition.hpp"

#include <algorithm>
#include <cmath>
#include <cstring>
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "src/draw/snapshot/lv_snapshot.h"
#include "src/misc/cache/instance/lv_image_cache.h"
#include "ui_theme.hpp"
#include "modules/display/screens/common.hpp"
#include "modules/display/display.hpp"

extern "C" bool brookesia_emote_get_frozen_frame(const uint8_t **data, uint32_t *w, uint32_t *h);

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
    constexpr int kSize = round_ui::kScreenSize;
    offset = std::clamp(offset, -kSize, kSize);
    const bool in_flight = (offset != 0 && offset != kSize && offset != -kSize);

    // Draw the curved dial and rim directly in RGB565. clip_corner would
    // introduce an additional offscreen layer in the software renderer.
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

    const bool horizontal = axis == DragAxis::Horizontal;
    if (horizontal) lv_obj_set_x(panel, offset);
    else lv_obj_set_y(panel, offset);

    if (!bg_emote || lv_obj_has_flag(bg_emote, LV_OBJ_FLAG_HIDDEN)) return;
    const int distance = offset < 0 ? -offset : offset;
    const int shift = in_flight ? (kSize - distance) / 4 : 0;
    int span = kSize;
    const auto *image = static_cast<const lv_image_dsc_t *>(lv_image_get_src(bg_emote));
    if (in_flight && image && image->header.w == kSize && image->header.h == kSize &&
        lv_obj_get_style_bg_opa(panel, LV_PART_MAIN) == LV_OPA_COVER) {
        // Equal-radius dials intersect halfway between their centers. Beyond
        // that chord, the foreground covers every visible pixel. Keep a guard
        // for the rim and antialiasing, wider when the two arcs almost coincide.
        constexpr int radius = round_ui::kScreenSize / 2;
        const int guard = (radius * 6 + distance - 1) / distance;
        span = std::min(kSize, radius + (distance + 1) / 2 + guard + shift);
    }
    // Shrink only the LVGL viewport, never the source. Pin the exposed edge
    // so every visible pixel keeps the same 1/4 parallax as a full-size image.
    const bool trailing = offset < 0;
    const auto anchor = horizontal ? LV_IMAGE_ALIGN_TOP_RIGHT : LV_IMAGE_ALIGN_BOTTOM_LEFT;
    lv_image_set_inner_align(bg_emote, span == kSize ? LV_IMAGE_ALIGN_CENTER :
                             trailing ? anchor : LV_IMAGE_ALIGN_TOP_LEFT);
    const int position = trailing ? kSize - span + shift : -shift;
    if (horizontal) {
        lv_obj_set_width(bg_emote, span);
        lv_obj_set_x(bg_emote, position);
    } else {
        lv_obj_set_height(bg_emote, span);
        lv_obj_set_y(bg_emote, position);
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
    if (bg_emote) {
        lv_obj_set_size(bg_emote, round_ui::kScreenSize, round_ui::kScreenSize);
        lv_obj_set_pos(bg_emote, 0, 0);
    }
}

namespace {

constexpr int kDialSize = round_ui::kScreenSize; // 360
constexpr int kDialHalf = kDialSize / 2;         // 180

struct DialLut {
    bool ready = false;
    int16_t outer_half[kDialSize]{};
    int16_t inner_half[kDialSize]{};
    uint8_t outer_aa[kDialSize]{};
};

DialLut s_dial_lut{};

void ensure_dial_lut()
{
    if (s_dial_lut.ready) return;
    constexpr float kCenter = (kDialSize - 1) * 0.5f; // 179.5f
    constexpr float kOuterR = static_cast<float>(kDialHalf);       // 180.0f
    constexpr float kInnerR = static_cast<float>(kDialHalf - 2);   // 178.0f (2px rim)
    for (int y = 0; y < kDialSize; ++y) {
        const float dy = static_cast<float>(y) - kCenter;
        const float o2 = kOuterR * kOuterR - dy * dy;
        const float i2 = kInnerR * kInnerR - dy * dy;
        const float oh = (o2 > 0.0f) ? std::sqrt(o2) : 0.0f;
        const float ih = (i2 > 0.0f) ? std::sqrt(i2) : 0.0f;
        const int oh_i = std::clamp(static_cast<int>(oh), 0, kDialHalf);
        const int ih_i = std::clamp(static_cast<int>(ih), 0, kDialHalf - 2);
        s_dial_lut.outer_half[y] = static_cast<int16_t>(oh_i);
        s_dial_lut.inner_half[y] = static_cast<int16_t>(ih_i);
        const float frac = oh - static_cast<float>(oh_i);
        s_dial_lut.outer_aa[y] = static_cast<uint8_t>(std::clamp(static_cast<int>(frac * 255.0f + 0.5f), 0, 255));
    }
    s_dial_lut.ready = true;
}

inline uint16_t blend_rgb565(uint16_t fg, uint16_t bg, uint8_t alpha)
{
    if (alpha >= 252) return fg;
    if (alpha <= 3) return bg;
    const uint32_t a = (static_cast<uint32_t>(alpha) + 4u) >> 3; // 0..32
    const uint32_t fg32 = (static_cast<uint32_t>(fg) | (static_cast<uint32_t>(fg) << 16)) & 0x07E0F81Fu;
    const uint32_t bg32 = (static_cast<uint32_t>(bg) | (static_cast<uint32_t>(bg) << 16)) & 0x07E0F81Fu;
    const uint32_t res = ((((fg32 - bg32) * a) >> 5) + bg32) & 0x07E0F81Fu;
    return static_cast<uint16_t>(res | (res >> 16));
}

inline void fill_u16_span(uint16_t *dst, int count, uint16_t val)
{
    if (count <= 0) return;
    int i = 0;
    if ((reinterpret_cast<uintptr_t>(dst) & 3u) != 0) {
        dst[0] = val;
        i = 1;
    }
    const uint32_t v32 = static_cast<uint32_t>(val) | (static_cast<uint32_t>(val) << 16);
    uint32_t *d32 = reinterpret_cast<uint32_t *>(dst + i);
    const int pairs = (count - i) >> 1;
    for (int p = 0; p < pairs; ++p) {
        d32[p] = v32;
    }
    i += pairs << 1;
    if (i < count) {
        dst[i] = val;
    }
}

inline void copy_bg_span(uint16_t *dst_row, int x0, int x1, const uint16_t *bg_row, int bg_dx)
{
    if (x0 > x1) return;
    if (!bg_row) {
        fill_u16_span(dst_row + x0, x1 - x0 + 1, 0x0000);
        return;
    }
    // Source coordinate is sx = x + bg_dx, valid when 0 <= sx < kDialSize.
    const int valid_x0 = std::max(x0, -bg_dx);
    const int valid_x1 = std::min(x1, kDialSize - 1 - bg_dx);
    if (valid_x0 > x0) {
        fill_u16_span(dst_row + x0, std::min(valid_x0, x1 + 1) - x0, 0x0000);
    }
    if (valid_x0 <= valid_x1) {
        std::memcpy(dst_row + valid_x0, bg_row + (valid_x0 + bg_dx),
                    static_cast<size_t>(valid_x1 - valid_x0 + 1) * sizeof(uint16_t));
    }
    if (valid_x1 < x1) {
        const int tail_x0 = std::max(x0, valid_x1 + 1);
        fill_u16_span(dst_row + tail_x0, x1 - tail_x0 + 1, 0x0000);
    }
}

inline uint16_t sample_bg_px(const uint16_t *bg_row, int x, int bg_dx)
{
    if (!bg_row) return 0x0000;
    const int sx = x + bg_dx;
    return (sx >= 0 && sx < kDialSize) ? bg_row[sx] : 0x0000;
}

void set_descendant_anims_paused(lv_obj_t *parent, bool pause, uint32_t now_tick)
{
    if (!parent) return;
    const uint32_t count = lv_obj_get_child_count(parent);
    for (uint32_t i = 0; i < count; ++i) {
        lv_obj_t *child = lv_obj_get_child(parent, static_cast<int32_t>(i));
        if (!child) continue;
        if (lv_anim_t *anim = lv_anim_get(child, nullptr)) {
            if (pause) {
                if (!lv_anim_is_paused(anim)) {
                    lv_anim_pause(anim);
                }
            } else if (lv_anim_is_paused(anim)) {
                anim->last_timer_run = now_tick;
                lv_anim_resume(anim);
            }
        }
        set_descendant_anims_paused(child, pause, now_tick);
    }
}

// Single shared 360x360 RGB565 composite frame in PSRAM (only 1 drag can occur at a time).
uint16_t *s_comp_px = nullptr;
uint32_t s_comp_stride_bytes = 0;
uint32_t s_comp_stride_px = 0;
lv_image_dsc_t s_comp_dsc{};

bool ensure_shared_comp_buf()
{
    if (s_comp_px != nullptr) return true;
    const uint32_t stride = lv_draw_buf_width_to_stride(kDialSize, LV_COLOR_FORMAT_RGB565);
    const size_t bytes = static_cast<size_t>(stride) * kDialSize;
    auto *px = static_cast<uint16_t *>(
        heap_caps_aligned_alloc(64, bytes, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
    if (!px) {
        ESP_LOGW("DialComp", "Failed to alloc shared composite buffer (%u B)", static_cast<unsigned>(bytes));
        return false;
    }
    std::memset(px, 0, bytes);
    s_comp_px = px;
    s_comp_stride_bytes = stride;
    s_comp_stride_px = stride / sizeof(uint16_t);
    s_comp_dsc.header.magic = LV_IMAGE_HEADER_MAGIC;
    s_comp_dsc.header.cf = LV_COLOR_FORMAT_RGB565;
    s_comp_dsc.header.w = kDialSize;
    s_comp_dsc.header.h = kDialSize;
    s_comp_dsc.header.stride = stride;
    s_comp_dsc.data_size = static_cast<uint32_t>(bytes);
    s_comp_dsc.data = reinterpret_cast<const uint8_t *>(px);
    ESP_LOGI("DialComp", "Shared RGB565 dial composite buffer ready in PSRAM (%u KB, 0 B SRAM)",
             static_cast<unsigned>(bytes / 1024u));
    return true;
}

} // namespace

DialDragCompositor::~DialDragCompositor()
{
    detach();
    if (snapshot_px_) {
        heap_caps_free(snapshot_px_);
        snapshot_px_ = nullptr;
    }
}

void DialDragCompositor::attach(lv_obj_t *root, lv_obj_t *panel, lv_obj_t *bg_emote, DragAxis axis)
{
    detach();
    root_ = root;
    panel_ = panel;
    bg_emote_ = bg_emote;
    axis_ = axis;
    offset_ = 0;
    compositing_ = false;
    using_fallback_ = false;
    if (!root_) return;

    canvas_ = lv_image_create(root_);
    if (canvas_) {
        lv_obj_set_pos(canvas_, 0, 0);
        lv_obj_set_size(canvas_, kDialSize, kDialSize);
        lv_obj_remove_flag(canvas_, LV_OBJ_FLAG_CLICKABLE);
        lv_obj_remove_flag(canvas_, LV_OBJ_FLAG_SCROLLABLE);
        lv_obj_add_flag(canvas_, LV_OBJ_FLAG_HIDDEN);
        lv_obj_move_foreground(canvas_);
    }
}

void DialDragCompositor::detach()
{
    if (idle_mirror_timer_) {
        lv_timer_delete(idle_mirror_timer_);
        idle_mirror_timer_ = nullptr;
    }
    if (root_) {
        lv_obj_set_style_bg_opa(root_, LV_OPA_COVER, 0);
    }
    canvas_ = nullptr;
    root_ = nullptr;
    panel_ = nullptr;
    bg_emote_ = nullptr;
    compositing_ = false;
    using_fallback_ = false;
    offset_ = 0;
}

void DialDragCompositor::pause_live_anims()
{
    if (!panel_) return;
    set_descendant_anims_paused(panel_, true, lv_tick_get());
}

void DialDragCompositor::resume_live_anims()
{
    if (!panel_) return;
    set_descendant_anims_paused(panel_, false, lv_tick_get());
}

bool DialDragCompositor::acquire_shared_comp(uint16_t **out_px, uint32_t *out_stride_px,
                                             const lv_image_dsc_t **out_dsc)
{
    if (!ensure_shared_comp_buf()) return false;
    if (out_px) *out_px = s_comp_px;
    if (out_stride_px) *out_stride_px = s_comp_stride_px;
    if (out_dsc) *out_dsc = &s_comp_dsc;
    return true;
}

bool DialDragCompositor::ensure_snapshot_buf()
{
    if (snapshot_px_ != nullptr) return true;
    const uint32_t stride = lv_draw_buf_width_to_stride(kDialSize, LV_COLOR_FORMAT_RGB565);
    const size_t bytes = static_cast<size_t>(stride) * kDialSize;
    auto *px = static_cast<uint16_t *>(
        heap_caps_aligned_alloc(64, bytes, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
    if (!px) {
        ESP_LOGW("DialComp", "Failed to alloc page snapshot buffer (%u B)", static_cast<unsigned>(bytes));
        return false;
    }
    if (lv_draw_buf_init(&snapshot_buf_, kDialSize, kDialSize, LV_COLOR_FORMAT_RGB565,
                         stride, px, bytes) != LV_RESULT_OK) {
        heap_caps_free(px);
        return false;
    }
    snapshot_px_ = px;
    snapshot_stride_bytes_ = stride;
    snapshot_stride_px_ = stride / sizeof(uint16_t);
    return true;
}

bool DialDragCompositor::capture_from_panel()
{
    if (!panel_ || !root_) return false;
    if (!ensure_snapshot_buf()) return false;

    const bool was_hidden = lv_obj_has_flag(panel_, LV_OBJ_FLAG_HIDDEN);
    const int32_t prev_x = lv_obj_get_style_x(panel_, LV_PART_MAIN);
    const int32_t prev_y = lv_obj_get_style_y(panel_, LV_PART_MAIN);
    const int32_t prev_rad = lv_obj_get_style_radius(panel_, LV_PART_MAIN);
    const int32_t prev_bw = lv_obj_get_style_border_width(panel_, LV_PART_MAIN);

    if (was_hidden) lv_obj_remove_flag(panel_, LV_OBJ_FLAG_HIDDEN);
    if (prev_x != 0) lv_obj_set_x(panel_, 0);
    if (prev_y != 0) lv_obj_set_y(panel_, 0);
    if (prev_rad != 0) lv_obj_set_style_radius(panel_, 0, LV_PART_MAIN);
    if (prev_bw != 0) lv_obj_set_style_border_width(panel_, 0, LV_PART_MAIN);

    lv_obj_update_layout(root_);
    lv_obj_update_layout(panel_);
    const lv_result_t res = lv_snapshot_take_to_draw_buf(panel_, LV_COLOR_FORMAT_RGB565, &snapshot_buf_);

    if (prev_rad != 0) lv_obj_set_style_radius(panel_, prev_rad, LV_PART_MAIN);
    if (prev_bw != 0) lv_obj_set_style_border_width(panel_, prev_bw, LV_PART_MAIN);
    if (prev_x != 0) lv_obj_set_x(panel_, prev_x);
    if (prev_y != 0) lv_obj_set_y(panel_, prev_y);
    if (was_hidden) lv_obj_add_flag(panel_, LV_OBJ_FLAG_HIDDEN);

    if (res != LV_RESULT_OK) {
        ESP_LOGW("DialComp", "Offscreen panel snapshot failed (res=%d)", static_cast<int>(res));
        return false;
    }
    snapshot_valid_ = true;
    mirror_stale_ = false;
    if (lv_screen_active() != root_ || compositing_) {
        pause_live_anims();
    }
    return true;
}

void DialDragCompositor::schedule_idle_mirror()
{
    if (idle_mirror_timer_) {
        lv_timer_reset(idle_mirror_timer_);
        return;
    }
    idle_mirror_timer_ = lv_timer_create([](lv_timer_t *t) {
        auto *self = static_cast<DialDragCompositor *>(lv_timer_get_user_data(t));
        if (!self) return;
        if (!self->mirror_stale_ || self->compositing_ || !self->root_ || !self->panel_) {
            lv_timer_delete(t);
            self->idle_mirror_timer_ = nullptr;
            return;
        }
        if (Display::get_instance().is_scroll_or_drag_active() ||
            Display::get_instance().is_interaction_busy()) {
            return;
        }
        lv_timer_delete(t);
        self->idle_mirror_timer_ = nullptr;
        if (lv_screen_active() == self->root_ && !lv_obj_has_flag(self->panel_, LV_OBJ_FLAG_HIDDEN)) {
            self->capture_from_panel();
        }
    }, 150, this);
}

void DialDragCompositor::mirror_live_flush(lv_display_t *disp, const lv_area_t &area, bool is_scrolling)
{
    if (!root_ || !panel_ || compositing_ || !snapshot_valid_ || !snapshot_px_) return;
    if (lv_obj_has_flag(panel_, LV_OBJ_FLAG_HIDDEN)) return;
    if (lv_display_get_screen_active(disp) != root_) return;

    const int width = lv_area_get_width(&area);
    const int height = lv_area_get_height(&area);
    const int area_px = width * height;
    // Never spend flush_cb time copying full-screen frames during active vertical scroll;
    // mark stale and capture once cleanly 150ms after scroll settles.
    if (is_scrolling && area_px > 25000) {
        mirror_stale_ = true;
        schedule_idle_mirror();
        return;
    }

    const auto *buf = lv_display_get_buf_active(disp);
    if (!buf || !buf->data || buf->header.cf != LV_COLOR_FORMAT_RGB565) return;
    const int x = area.x1 - lv_display_get_offset_x(disp);
    const int y = area.y1 - lv_display_get_offset_y(disp);
    if (x < 0 || y < 0 || width <= 0 || height <= 0 || x + width > kDialSize || y + height > kDialSize) return;
    const bool partial = lv_display_get_render_mode(disp) == LV_DISPLAY_RENDER_MODE_PARTIAL;
    const int src_x = partial ? 0 : x;
    const int src_y = partial ? 0 : y;
    const size_t end = static_cast<size_t>(src_y + height - 1) * buf->header.stride +
                       static_cast<size_t>(src_x + width) * sizeof(uint16_t);
    if (src_x + width > buf->header.w || src_y + height > buf->header.h ||
        static_cast<size_t>(src_x + width) * sizeof(uint16_t) > buf->header.stride ||
        end > buf->data_size) {
        return;
    }

    const uint8_t *src_base = buf->data + static_cast<size_t>(src_y) * buf->header.stride +
                              static_cast<size_t>(src_x) * sizeof(uint16_t);
    const size_t row_bytes = static_cast<size_t>(width) * sizeof(uint16_t);
    for (int r = 0; r < height; ++r) {
        std::memcpy(snapshot_px_ + static_cast<size_t>(y + r) * snapshot_stride_px_ + x,
                    src_base + static_cast<size_t>(r) * buf->header.stride,
                    row_bytes);
    }
    if (x == 0 && y == 0 && width == kDialSize && height == kDialSize) {
        mirror_stale_ = false;
    }
}

bool DialDragCompositor::ensure_ready_for_drag()
{
    if (!panel_ || !root_ || !canvas_) return false;
    if (!ensure_shared_comp_buf()) return false;
    if (snapshot_valid_ && !mirror_stale_ && snapshot_px_) return true;
    return capture_from_panel();
}

void DialDragCompositor::compose_frame(int offset)
{
    ensure_dial_lut();
    const uint8_t *bg_raw = nullptr;
    uint32_t bg_w = 0;
    uint32_t bg_h = 0;
    const uint16_t *bg_px = nullptr;
    if (brookesia_emote_get_frozen_frame(&bg_raw, &bg_w, &bg_h) &&
        bg_raw && bg_w == kDialSize && bg_h == kDialSize) {
        bg_px = reinterpret_cast<const uint16_t *>(bg_raw);
    }

    // Fully settled on live page
    if (offset == 0) {
        for (int y = 0; y < kDialSize; ++y) {
            std::memcpy(s_comp_px + static_cast<size_t>(y) * s_comp_stride_px,
                        snapshot_px_ + static_cast<size_t>(y) * snapshot_stride_px_,
                        static_cast<size_t>(kDialSize) * sizeof(uint16_t));
        }
        return;
    }

    // Fully dismissed to Emote -> pure frozen Emote at (0,0) for tear-free BackToEmote handoff
    if (offset <= -kDialSize || offset >= kDialSize) {
        for (int y = 0; y < kDialSize; ++y) {
            uint16_t *dst_row = s_comp_px + static_cast<size_t>(y) * s_comp_stride_px;
            if (bg_px) {
                std::memcpy(dst_row, bg_px + static_cast<size_t>(y) * kDialSize,
                            static_cast<size_t>(kDialSize) * sizeof(uint16_t));
            } else {
                fill_u16_span(dst_row, kDialSize, 0x0000);
            }
        }
        return;
    }

    // In-flight fused single-pass compositor: 1/4 parallax Emote + R=180 circular dial + 2px AA rim
    const bool horizontal = (axis_ == DragAxis::Horizontal);
    const int dist = (offset < 0) ? -offset : offset;
    const int shift = (kDialSize - dist) / 4;
    const int bg_dx = horizontal ? ((offset > 0) ? shift : -shift) : 0;
    const int bg_dy = horizontal ? 0 : ((offset > 0) ? shift : -shift);
    const int fg_dx = horizontal ? offset : 0;
    const int fg_dy = horizontal ? 0 : offset;
    const uint16_t rim_u16 = lv_color_to_u16(lv_col(theme().rim));

    for (int y = 0; y < kDialSize; ++y) {
        uint16_t *dst_row = s_comp_px + static_cast<size_t>(y) * s_comp_stride_px;
        // Skip pixels strictly outside the round physical LCD bezel (+4px guard)
        const int lcd_h = s_dial_lut.outer_half[y];
        const int vx0 = std::max(0, kDialHalf - lcd_h - 4);
        const int vx1 = std::min(kDialSize - 1, kDialHalf - 1 + lcd_h + 4);

        const int bg_y = y + bg_dy;
        const uint16_t *bg_row = (bg_px && bg_y >= 0 && bg_y < kDialSize)
                                     ? (bg_px + static_cast<size_t>(bg_y) * kDialSize)
                                     : nullptr;

        const int py = y - fg_dy;
        if (py < 0 || py >= kDialSize) {
            copy_bg_span(dst_row, vx0, vx1, bg_row, bg_dx);
            continue;
        }

        const int oh = s_dial_lut.outer_half[py];
        if (oh <= 0) {
            copy_bg_span(dst_row, vx0, vx1, bg_row, bg_dx);
            continue;
        }
        const int ih = s_dial_lut.inner_half[py];
        const uint8_t o_aa = s_dial_lut.outer_aa[py];

        const int ox0 = kDialHalf - oh + fg_dx;
        const int ox1 = kDialHalf - 1 + oh + fg_dx;

        // Completely outside visible horizontal span
        if (ox1 < vx0 || ox0 > vx1) {
            copy_bg_span(dst_row, vx0, vx1, bg_row, bg_dx);
            continue;
        }

        const uint16_t *snap_row = snapshot_px_ + static_cast<size_t>(py) * snapshot_stride_px_;

        // 1. Left exposed Emote + 1px AA outer edge
        const int left_bg_end = std::min(vx1, ox0 - 1);
        if (vx0 <= left_bg_end) {
            copy_bg_span(dst_row, vx0, left_bg_end, bg_row, bg_dx);
            if (o_aa > 3 && ox0 - 1 >= vx0 && ox0 - 1 <= vx1) {
                dst_row[ox0 - 1] = blend_rgb565(rim_u16, sample_bg_px(bg_row, ox0 - 1, bg_dx), o_aa);
            }
        }

        // 2. Foreground dial: rim + interior snapshot
        const int clip_ox0 = std::max(vx0, ox0);
        const int clip_ox1 = std::min(vx1, ox1);
        if (ih > 0) {
            const int ix0 = kDialHalf - ih + fg_dx;
            const int ix1 = kDialHalf - 1 + ih + fg_dx;

            // Left 2px circular rim
            const int lr0 = clip_ox0;
            const int lr1 = std::min(clip_ox1, ix0 - 1);
            if (lr0 <= lr1) {
                fill_u16_span(dst_row + lr0, lr1 - lr0 + 1, rim_u16);
            }

            // Interior foreground snapshot (pure linear memcpy, zero mask overhead!)
            const int in0 = std::max(clip_ox0, ix0);
            const int in1 = std::min(clip_ox1, ix1);
            if (in0 <= in1) {
                std::memcpy(dst_row + in0, snap_row + (in0 - fg_dx),
                            static_cast<size_t>(in1 - in0 + 1) * sizeof(uint16_t));
            }

            // Right 2px circular rim
            const int rr0 = std::max(clip_ox0, ix1 + 1);
            const int rr1 = clip_ox1;
            if (rr0 <= rr1) {
                fill_u16_span(dst_row + rr0, rr1 - rr0 + 1, rim_u16);
            }
        } else {
            // Top/bottom 2px cap rows of the circle: pure rim
            if (clip_ox0 <= clip_ox1) {
                fill_u16_span(dst_row + clip_ox0, clip_ox1 - clip_ox0 + 1, rim_u16);
            }
        }

        // 3. Right exposed Emote + 1px AA outer edge
        const int right_bg_start = std::max(vx0, ox1 + 1);
        if (right_bg_start <= vx1) {
            copy_bg_span(dst_row, right_bg_start, vx1, bg_row, bg_dx);
            if (o_aa > 3 && ox1 + 1 >= vx0 && ox1 + 1 <= vx1) {
                dst_row[ox1 + 1] = blend_rgb565(rim_u16, sample_bg_px(bg_row, ox1 + 1, bg_dx), o_aa);
            }
        }
    }
}

void DialDragCompositor::set_offset(int offset)
{
    if (!panel_) return;
    offset = std::clamp(offset, -kDialSize, kDialSize);
    if (compositing_ && offset == offset_) {
        return;
    }
    offset_ = offset;

    if (!compositing_) {
        pause_live_anims();
        if (ensure_ready_for_drag()) {
            compositing_ = true;
            using_fallback_ = false;
            if (idle_mirror_timer_) {
                lv_timer_delete(idle_mirror_timer_);
                idle_mirror_timer_ = nullptr;
            }
            if (bg_emote_) lv_obj_add_flag(bg_emote_, LV_OBJ_FLAG_HIDDEN);
            lv_obj_add_flag(panel_, LV_OBJ_FLAG_HIDDEN);
            // Opaque 360x360 canvas_ covers root_ completely; skip redundant root PPA black fill (~1.7ms/frame).
            if (root_) lv_obj_set_style_bg_opa(root_, LV_OPA_TRANSP, 0);
            if (canvas_) {
                lv_image_set_src(canvas_, &s_comp_dsc);
                lv_obj_move_foreground(canvas_);
                lv_obj_remove_flag(canvas_, LV_OBJ_FLAG_HIDDEN);
            }
        } else {
            compositing_ = true;
            using_fallback_ = true;
        }
    }

    if (using_fallback_) {
        apply_round_dial_drag(panel_, bg_emote_, axis_, offset);
        return;
    }

    compose_frame(offset);
    if (canvas_) {
        lv_obj_invalidate(canvas_);
    }
}

void DialDragCompositor::finish_drag(bool show_live_panel)
{
    if (using_fallback_) {
        reset_round_dial_drag(panel_, bg_emote_);
        if (show_live_panel && panel_) {
            lv_obj_set_pos(panel_, 0, 0);
            lv_obj_remove_flag(panel_, LV_OBJ_FLAG_HIDDEN);
            if (bg_emote_) lv_obj_add_flag(bg_emote_, LV_OBJ_FLAG_HIDDEN);
            resume_live_anims();
        } else {
            pause_live_anims();
        }
        compositing_ = false;
        using_fallback_ = false;
        offset_ = show_live_panel ? 0 : offset_;
        return;
    }

    if (show_live_panel) {
        compositing_ = false;
        offset_ = 0;
        if (root_) lv_obj_set_style_bg_opa(root_, LV_OPA_COVER, 0);
        if (panel_) {
            reset_round_dial_drag(panel_, bg_emote_);
            lv_obj_set_pos(panel_, 0, 0);
            lv_obj_remove_flag(panel_, LV_OBJ_FLAG_HIDDEN);
        }
        if (bg_emote_) lv_obj_add_flag(bg_emote_, LV_OBJ_FLAG_HIDDEN);
        if (canvas_) lv_obj_add_flag(canvas_, LV_OBJ_FLAG_HIDDEN);
        resume_live_anims();
    } else {
        // Exiting to Emote: keep canvas_ showing pure frozen Emote at ±360 until DrawSource switches
        compositing_ = false;
        pause_live_anims();
        if (panel_) {
            reset_round_dial_drag(panel_, bg_emote_);
            lv_obj_set_pos(panel_, 0, 0);
        }
    }
}

void DialDragCompositor::reset(bool resume_anims)
{
    if (idle_mirror_timer_) {
        lv_timer_delete(idle_mirror_timer_);
        idle_mirror_timer_ = nullptr;
    }
    compositing_ = false;
    using_fallback_ = false;
    offset_ = 0;
    if (root_) lv_obj_set_style_bg_opa(root_, LV_OPA_COVER, 0);
    if (canvas_) lv_obj_add_flag(canvas_, LV_OBJ_FLAG_HIDDEN);
    if (bg_emote_) lv_obj_add_flag(bg_emote_, LV_OBJ_FLAG_HIDDEN);
    if (panel_) {
        reset_round_dial_drag(panel_, bg_emote_);
        lv_obj_set_pos(panel_, 0, 0);
        lv_obj_remove_flag(panel_, LV_OBJ_FLAG_HIDDEN);
    }
    if (resume_anims) {
        resume_live_anims();
    } else {
        pause_live_anims();
    }
}

namespace {

inline uint32_t decode_utf8_next(const char *s, size_t &i)
{
    const uint8_t c0 = static_cast<uint8_t>(s[i]);
    if (c0 == 0) return 0;
    if (c0 < 0x80u) {
        ++i;
        return c0;
    }
    if ((c0 & 0xE0u) == 0xC0u && s[i + 1]) {
        const uint32_t cp = ((c0 & 0x1Fu) << 6) | (static_cast<uint8_t>(s[i + 1]) & 0x3Fu);
        i += 2;
        return cp;
    }
    if ((c0 & 0xF0u) == 0xE0u && s[i + 1] && s[i + 2]) {
        const uint32_t cp = ((c0 & 0x0Fu) << 12) |
                            ((static_cast<uint8_t>(s[i + 1]) & 0x3Fu) << 6) |
                            (static_cast<uint8_t>(s[i + 2]) & 0x3Fu);
        i += 3;
        return cp;
    }
    if ((c0 & 0xF8u) == 0xF0u && s[i + 1] && s[i + 2] && s[i + 3]) {
        const uint32_t cp = ((c0 & 0x07u) << 18) |
                            ((static_cast<uint8_t>(s[i + 1]) & 0x3Fu) << 12) |
                            ((static_cast<uint8_t>(s[i + 2]) & 0x3Fu) << 6) |
                            (static_cast<uint8_t>(s[i + 3]) & 0x3Fu);
        i += 4;
        return cp;
    }
    ++i;
    return 0;
}

void warm_visible_labels_recursive(lv_obj_t *obj, lv_draw_buf_t *scratch_buf,
                                   uint32_t &seen, uint32_t skip_before, uint32_t &warmed,
                                   int64_t deadline_us, bool &timed_out)
{
    if (!obj || timed_out || lv_obj_has_flag(obj, LV_OBJ_FLAG_HIDDEN)) return;
    if (lv_obj_check_type(obj, &lv_label_class)) {
        const char *txt = lv_label_get_text(obj);
        const lv_font_t *font = lv_obj_get_style_text_font(obj, LV_PART_MAIN);
        if (txt && txt[0] != '\0' && font) {
            size_t idx = 0;
            while (txt[idx] != '\0') {
                const uint32_t cp = decode_utf8_next(txt, idx);
                if (cp < 0x21u) continue;
                if (seen < skip_before) {
                    ++seen;
                    continue;
                }
                if (esp_timer_get_time() >= deadline_us) {
                    timed_out = true;
                    return;
                }
                ++seen;
                lv_font_glyph_dsc_t g{};
                if (!lv_font_get_glyph_dsc(font, &g, cp, 0) || !g.resolved_font ||
                    g.box_w == 0 || g.box_h == 0 || g.box_w > 32 || g.box_h > 32) {
                    continue;
                }
                const uint32_t stride = lv_draw_buf_width_to_stride(g.box_w, LV_COLOR_FORMAT_A8);
                if (stride * g.box_h > scratch_buf->data_size) continue;
                if (lv_draw_buf_reshape(scratch_buf, LV_COLOR_FORMAT_A8, g.box_w, g.box_h, LV_STRIDE_AUTO)) {
                    (void)lv_font_get_glyph_bitmap(&g, scratch_buf);
                    ++warmed;
                }
            }
        }
    }
    const uint32_t count = lv_obj_get_child_count(obj);
    for (uint32_t i = 0; i < count && !timed_out; ++i) {
        warm_visible_labels_recursive(lv_obj_get_child(obj, static_cast<int32_t>(i)),
                                      scratch_buf, seen, skip_before, warmed, deadline_us, timed_out);
    }
}

} // namespace

bool prewarm_screen_layout_and_glyphs(lv_obj_t *root, uint32_t *glyph_cursor,
                                      uint32_t *warmed_out, int64_t budget_us)
{
    if (!root) return true;
    const uint32_t skip_before = glyph_cursor ? *glyph_cursor : 0u;
    const int64_t deadline_us = esp_timer_get_time() + std::max<int64_t>(4000, budget_us);
    if (skip_before == 0u) {
        lv_obj_update_layout(root);
    }
    constexpr uint32_t kScratchBytes = 1024u;
    auto *scratch_px = static_cast<uint8_t *>(
        heap_caps_aligned_alloc(64, kScratchBytes, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
    if (!scratch_px) return true;
    lv_draw_buf_t scratch_buf{};
    uint32_t seen = 0;
    uint32_t warmed = 0;
    bool timed_out = false;
    if (lv_draw_buf_init(&scratch_buf, 32, 32, LV_COLOR_FORMAT_A8, 32, scratch_px, kScratchBytes) == LV_RESULT_OK) {
        warm_visible_labels_recursive(root, &scratch_buf, seen, skip_before, warmed, deadline_us, timed_out);
    }
    heap_caps_free(scratch_px);
    if (warmed_out) *warmed_out += warmed;
    if (glyph_cursor) *glyph_cursor = timed_out ? seen : 0u;
    return !timed_out;
}

} // namespace watch_ui
