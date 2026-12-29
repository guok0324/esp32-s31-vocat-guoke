/*
 * SPDX-FileCopyrightText: 2026 Espressif Systems (Shanghai) CO LTD
 *
 * SPDX-License-Identifier: CC0-1.0
 */
#pragma once

#include <atomic>
#include <cstdint>
#include "lvgl.h"

namespace watch_ui {

void animate_tap(lv_obj_t *target);

// A single LVGL animation drives all geometry in a short UI transition.
bool animate_progress(lv_obj_t *target, void *context, int from, int to, uint32_t duration,
                      lv_anim_custom_exec_cb_t step, lv_anim_completed_cb_t done);

void position_card_reveal(lv_obj_t *clip, const lv_area_t &origin, int radius,
                          int progress, lv_obj_t *content = nullptr);
void position_disc_reveal(lv_obj_t *disc, const lv_area_t &origin, int progress);

enum class DragAxis : uint8_t {
    Horizontal = 0, // MinusOne (-360..0) & Launcher (+360..0)
    Vertical   = 1, // Notifications (-360..0) & ControlCenter (+360..0)
};

/*
 * Flagship Round-Dial Follow-Drag Visual Decorator:
 * - While dragging (offset != 0): turns `panel` into a true R=180 circular watch
 *   dial (LV_RADIUS_CIRCLE) with a subtle 2px glass-edge rim and shifts the frozen
 *   Emote backdrop by ~1/4 parallax — completely eliminating the harsh straight
 *   vertical/horizontal guillotine line!
 * - When settled (offset == 0): restores radius=0, border_width=0, and resets Emote
 *   pos(0,0) so static viewing and in-page scrolling pay ZERO clipping overhead.
 */
void apply_round_dial_drag(lv_obj_t *panel, lv_obj_t *bg_emote, DragAxis axis, int offset);

/* Restores settled zero-overhead state cleanly (radius=0, border=0, bg at 0,0). */
void reset_round_dial_drag(lv_obj_t *panel, lv_obj_t *bg_emote);

/*
 * WatchOS-style Compositor Layer Snapshot Engine for 4-way Round-Dial Swipes:
 * - Pre-renders the swipe page (`panel_`) offscreen into a 360x360 RGB565 PSRAM buffer
 *   (0 B internal SRAM) when Emote is idle, and incrementally mirrors small live flushes
 *   so exit drags capture the live state in 0 ms.
 * - During drag & settle (offset != 0), hides `panel_` and composites `bg_emote` (1/4 parallax)
 *   + page snapshot (exact R=180 circular dial + 2px AA rim) into a single shared PSRAM frame
 *   in one fused scanline pass (~2-3 ms/frame, ~60 fps QSPI ceiling, zero widget redraws).
 * - At settle (offset == 0), hides the composite canvas and exposes the live `panel_` in 1 tick
 *   with zero rebuilds and zero visual jump.
 */
class DialDragCompositor {
public:
    DialDragCompositor() = default;
    ~DialDragCompositor();

    DialDragCompositor(const DialDragCompositor &) = delete;
    DialDragCompositor &operator=(const DialDragCompositor &) = delete;

    void attach(lv_obj_t *root, lv_obj_t *panel, lv_obj_t *bg_emote, DragAxis axis);
    void detach();

    bool capture_from_panel();
    void mirror_live_flush(lv_display_t *disp, const lv_area_t &area, bool is_scrolling);
    bool ensure_ready_for_drag();
    void set_offset(int offset);
    void finish_drag(bool show_live_panel);
    void reset(bool resume_anims = true);
    void pause_live_anims();
    void resume_live_anims();

    void mark_dirty() { dirty_.store(true, std::memory_order_release); }
    bool consume_dirty() { return dirty_.exchange(false, std::memory_order_acq_rel); }
    bool is_dirty() const { return dirty_.load(std::memory_order_acquire); }
    bool is_mirror_stale() const { return mirror_stale_; }
    bool has_snapshot() const { return snapshot_valid_ && snapshot_px_ != nullptr; }
    bool is_compositing() const { return compositing_; }
    int offset() const { return offset_; }
    const uint16_t *snapshot_px() const { return snapshot_valid_ ? snapshot_px_ : nullptr; }
    uint32_t snapshot_stride_px() const { return snapshot_stride_px_; }
    static bool acquire_shared_comp(uint16_t **out_px, uint32_t *out_stride_px, const lv_image_dsc_t **out_dsc);

private:
    bool ensure_snapshot_buf();
    void compose_frame(int offset);
    void schedule_idle_mirror();

    lv_obj_t *root_ = nullptr;
    lv_obj_t *panel_ = nullptr;
    lv_obj_t *bg_emote_ = nullptr;
    lv_obj_t *canvas_ = nullptr;
    DragAxis axis_ = DragAxis::Horizontal;

    uint16_t *snapshot_px_ = nullptr;
    uint32_t snapshot_stride_bytes_ = 0;
    uint32_t snapshot_stride_px_ = 0;
    lv_draw_buf_t snapshot_buf_{};
    lv_timer_t *idle_mirror_timer_ = nullptr;

    std::atomic<bool> dirty_{true};
    bool snapshot_valid_ = false;
    bool mirror_stale_ = false;
    bool compositing_ = false;
    bool using_fallback_ = false;
    int offset_ = 0;
};

// Time-sliced offscreen layout + PSRAM FontCache warm-up for a screen's visible widgets (0 B SRAM).
// Returns true when this screen is fully warmed; otherwise advances *glyph_cursor for the next idle tick.
bool prewarm_screen_layout_and_glyphs(lv_obj_t *root, uint32_t *glyph_cursor,
                                      uint32_t *warmed_out = nullptr, int64_t budget_us = 18000);

} // namespace watch_ui
