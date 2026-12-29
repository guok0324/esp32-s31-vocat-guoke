#pragma once

#include "sdkconfig.h"
#include <atomic>
#include <cstdint>
#include "lvgl.h"

#if CONFIG_SOC_PPA_SUPPORTED
#include "driver/ppa.h"
#include "esp_cache.h"
#include "esp_private/esp_cache_private.h"
#include "esp_log.h"
#include "esp_memory_utils.h"
#include "esp_timer.h"
#include "lvgl_private.h"
#include "src/draw/sw/lv_draw_sw.h"
#include "src/draw/sw/blend/lv_draw_sw_blend.h"
#include "src/draw/sw/blend/lv_draw_sw_blend_private.h"
#include "src/draw/sw/blend/lv_draw_sw_blend_to_rgb565.h"
#include "modules/camera_capture.hpp"
#endif

namespace vocat_ppa_accel {

struct Stats {
    uint32_t fills = 0;
    uint32_t blends = 0;
    uint32_t fallbacks = 0;
    uint64_t hw_us = 0;
};

#if CONFIG_SOC_PPA_SUPPORTED

namespace detail {

inline ppa_client_handle_t s_fill_client = nullptr;
inline ppa_client_handle_t s_blend_client = nullptr;
inline size_t s_ext_align = 64;
inline size_t s_int_align = 64;
inline bool s_installed = false;
inline std::atomic<uint32_t> s_fills{0};
inline std::atomic<uint32_t> s_blends{0};
inline std::atomic<uint32_t> s_fallbacks{0};
inline std::atomic<uint64_t> s_hw_us{0};

// PPA fill pays a full draw-buffer cache sync (~259KB); only offload giant fills >= 40K px
// where HW fill beats LVGL's cached 32-byte/iter CPU fill.
constexpr int32_t kMinFillPixels = 40960;
constexpr int32_t kMinBlendPixels = 4096;

inline size_t mem_align_for(const void *ptr)
{
    return esp_ptr_external_ram(ptr) ? s_ext_align : s_int_align;
}

inline void sw_fallback_rgb565(lv_draw_task_t *t, const lv_draw_sw_blend_dsc_t *blend_dsc,
                               const lv_area_t &initial_blend_area)
{
    lv_layer_t *layer = t->target_layer;
    const uint32_t layer_stride_byte = layer->draw_buf->header.stride;
    lv_area_t blend_area = initial_blend_area;

    if (blend_dsc->src_buf == nullptr) {
        lv_draw_sw_blend_fill_dsc_t fill_dsc{};
        fill_dsc.dest_w = lv_area_get_width(&blend_area);
        fill_dsc.dest_h = lv_area_get_height(&blend_area);
        fill_dsc.dest_stride = layer_stride_byte;
        fill_dsc.opa = blend_dsc->opa;
        fill_dsc.color = blend_dsc->color;
        fill_dsc.mask_stride = 0;
        if (blend_dsc->mask_buf != nullptr && blend_dsc->mask_res != LV_DRAW_SW_MASK_RES_FULL_COVER) {
            fill_dsc.mask_buf = blend_dsc->mask_buf;
            fill_dsc.mask_stride = blend_dsc->mask_stride == 0
                                       ? lv_area_get_width(blend_dsc->mask_area)
                                       : blend_dsc->mask_stride;
            fill_dsc.mask_buf += fill_dsc.mask_stride * (blend_area.y1 - blend_dsc->mask_area->y1) +
                                 (blend_area.x1 - blend_dsc->mask_area->x1);
        }
        fill_dsc.relative_area = blend_area;
        lv_area_move(&fill_dsc.relative_area, -layer->buf_area.x1, -layer->buf_area.y1);
        fill_dsc.dest_buf = lv_draw_layer_go_to_xy(layer,
                                                   blend_area.x1 - layer->buf_area.x1,
                                                   blend_area.y1 - layer->buf_area.y1);
        lv_draw_sw_blend_color_to_rgb565(&fill_dsc);
        return;
    }

    if (!blend_dsc->src_area || !lv_area_intersect(&blend_area, &blend_area, blend_dsc->src_area)) {
        return;
    }
    if (blend_dsc->mask_area && !lv_area_intersect(&blend_area, &blend_area, blend_dsc->mask_area)) {
        return;
    }

    lv_draw_sw_blend_image_dsc_t image_dsc{};
    image_dsc.dest_w = lv_area_get_width(&blend_area);
    image_dsc.dest_h = lv_area_get_height(&blend_area);
    image_dsc.dest_stride = layer_stride_byte;
    image_dsc.opa = blend_dsc->opa;
    image_dsc.blend_mode = blend_dsc->blend_mode;
    image_dsc.src_stride = blend_dsc->src_stride;
    image_dsc.src_color_format = blend_dsc->src_color_format;

    const auto *src_buf = static_cast<const uint8_t *>(blend_dsc->src_buf);
    const uint32_t src_bpp = lv_color_format_get_bpp(blend_dsc->src_color_format);
    src_buf += static_cast<size_t>(image_dsc.src_stride) * (blend_area.y1 - blend_dsc->src_area->y1);
    src_buf += (static_cast<size_t>(blend_area.x1 - blend_dsc->src_area->x1) * src_bpp) >> 3;
    image_dsc.src_buf = src_buf;
    image_dsc.mask_stride = 0;

    if (blend_dsc->mask_buf != nullptr && blend_dsc->mask_res != LV_DRAW_SW_MASK_RES_FULL_COVER) {
        image_dsc.mask_buf = blend_dsc->mask_buf;
        image_dsc.mask_stride = blend_dsc->mask_stride
                                    ? blend_dsc->mask_stride
                                    : lv_area_get_width(blend_dsc->mask_area);
        image_dsc.mask_buf += image_dsc.mask_stride * (blend_area.y1 - blend_dsc->mask_area->y1) +
                              (blend_area.x1 - blend_dsc->mask_area->x1);
    }

    image_dsc.relative_area = blend_area;
    lv_area_move(&image_dsc.relative_area, -layer->buf_area.x1, -layer->buf_area.y1);
    image_dsc.src_area = *blend_dsc->src_area;
    lv_area_move(&image_dsc.src_area, -layer->buf_area.x1, -layer->buf_area.y1);
    image_dsc.dest_buf = lv_draw_layer_go_to_xy(layer,
                                                blend_area.x1 - layer->buf_area.x1,
                                                blend_area.y1 - layer->buf_area.y1);
    lv_draw_sw_blend_image_to_rgb565(&image_dsc);
}

inline void blend_handler_rgb565(lv_draw_task_t *t, const lv_draw_sw_blend_dsc_t *dsc)
{
    lv_layer_t *layer = t->target_layer;
    lv_area_t block_area;
    if (!layer || !layer->draw_buf || !lv_area_intersect(&block_area, dsc->blend_area, &t->clip_area)) {
        return;
    }

    // Strict camera coexistence guard: yield PPA/PSRAM burst bandwidth to DVP capture
    // across startup, streaming, and teardown.
    if (camera_capture::is_busy()) {
        sw_fallback_rgb565(t, dsc, block_area);
        return;
    }

    if (dsc->mask_buf && dsc->mask_res != LV_DRAW_SW_MASK_RES_FULL_COVER &&
        dsc->mask_res != LV_DRAW_SW_MASK_RES_UNKNOWN) {
        sw_fallback_rgb565(t, dsc, block_area);
        return;
    }

    void *bg_buf = layer->draw_buf->data;
    if (!bg_buf || (!esp_ptr_external_ram(bg_buf) && !esp_ptr_internal(bg_buf))) {
        sw_fallback_rgb565(t, dsc, block_area);
        return;
    }

    const int32_t bg_w = lv_area_get_width(&layer->buf_area);
    const int32_t bg_h = lv_area_get_height(&layer->buf_area);
    const size_t bg_align = mem_align_for(bg_buf);
    const size_t bg_bytes = static_cast<size_t>(bg_w) * static_cast<size_t>(bg_h) * 2u;
    if (bg_w <= 0 || bg_h <= 0 || layer->draw_buf->header.stride != static_cast<uint32_t>(bg_w * 2) ||
        layer->draw_buf->data_size < bg_bytes ||
        (bg_align > 0 && ((reinterpret_cast<uintptr_t>(bg_buf) & (bg_align - 1)) != 0 ||
                          (layer->draw_buf->data_size & (bg_align - 1)) != 0))) {
        sw_fallback_rgb565(t, dsc, block_area);
        return;
    }

    if (block_area.x1 < layer->buf_area.x1 || block_area.y1 < layer->buf_area.y1 ||
        block_area.x2 > layer->buf_area.x2 || block_area.y2 > layer->buf_area.y2) {
        sw_fallback_rgb565(t, dsc, block_area);
        return;
    }

    const uint32_t block_w = static_cast<uint32_t>(lv_area_get_width(&block_area));
    const uint32_t block_h = static_cast<uint32_t>(lv_area_get_height(&block_area));
    const int32_t area_px = static_cast<int32_t>(block_w * block_h);
    const uint32_t bg_off_x = static_cast<uint32_t>(block_area.x1 - layer->buf_area.x1);
    const uint32_t bg_off_y = static_cast<uint32_t>(block_area.y1 - layer->buf_area.y1);

    // 1. Large opaque solid fills -> PPA Fill engine
    if (dsc->src_buf == nullptr) {
        if (s_fill_client && dsc->opa >= LV_OPA_MAX && area_px >= kMinFillPixels) {
            const lv_color32_t c32 = lv_color_to_32(dsc->color, LV_OPA_COVER);
            const uint32_t argb = (static_cast<uint32_t>(c32.alpha) << 24) |
                                  (static_cast<uint32_t>(c32.red) << 16) |
                                  (static_cast<uint32_t>(c32.green) << 8) |
                                  static_cast<uint32_t>(c32.blue);
            ppa_fill_oper_config_t cfg{};
            cfg.out.buffer = bg_buf;
            cfg.out.buffer_size = layer->draw_buf->data_size;
            cfg.out.pic_w = static_cast<uint32_t>(bg_w);
            cfg.out.pic_h = static_cast<uint32_t>(bg_h);
            cfg.out.block_offset_x = bg_off_x;
            cfg.out.block_offset_y = bg_off_y;
            cfg.out.fill_cm = PPA_FILL_COLOR_MODE_RGB565;
            cfg.fill_block_w = block_w;
            cfg.fill_block_h = block_h;
            cfg.fill_argb_color.val = argb;
            cfg.mode = PPA_TRANS_MODE_BLOCKING;

            const int64_t t0 = esp_timer_get_time();
            if (ppa_do_fill(s_fill_client, &cfg) == ESP_OK) {
                s_fills.fetch_add(1, std::memory_order_relaxed);
                s_hw_us.fetch_add(static_cast<uint64_t>(esp_timer_get_time() - t0), std::memory_order_relaxed);
                return;
            }
            s_fallbacks.fetch_add(1, std::memory_order_relaxed);
        }
        sw_fallback_rgb565(t, dsc, block_area);
        return;
    }

    // 2. Large RAM-resident ARGB8888 or translucent RGB565 blits -> PPA Blend engine.
    //    Skip opaque RGB565 -> RGB565 (SW memcpy uses 2x RAM traffic vs ppa_do_blend's 3x + cache sync).
    const bool ppa_worthy_blit =
        (dsc->src_color_format == LV_COLOR_FORMAT_ARGB8888) ||
        (dsc->src_color_format == LV_COLOR_FORMAT_RGB565 && dsc->opa < LV_OPA_MAX);
    if (s_blend_client && dsc->blend_mode == LV_BLEND_MODE_NORMAL && dsc->src_area && ppa_worthy_blit &&
        (esp_ptr_external_ram(dsc->src_buf) || esp_ptr_internal(dsc->src_buf))) {
        lv_area_t clipped;
        if (!lv_area_intersect(&clipped, &block_area, dsc->src_area)) {
            return;
        }
        const uint32_t cw = static_cast<uint32_t>(lv_area_get_width(&clipped));
        const uint32_t ch = static_cast<uint32_t>(lv_area_get_height(&clipped));
        if (static_cast<int32_t>(cw * ch) >= kMinBlendPixels) {
            const uint32_t src_px_bytes = (dsc->src_color_format == LV_COLOR_FORMAT_ARGB8888) ? 4u : 2u;
            const uint32_t src_area_w = static_cast<uint32_t>(lv_area_get_width(dsc->src_area));
            const uint32_t src_area_h = static_cast<uint32_t>(lv_area_get_height(dsc->src_area));
            const uint32_t src_stride = dsc->src_stride ? dsc->src_stride : (src_area_w * src_px_bytes);
            if ((src_stride % src_px_bytes) == 0) {
                const uint32_t src_pic_w = src_stride / src_px_bytes;
                const uint32_t src_off_x = static_cast<uint32_t>(clipped.x1 - dsc->src_area->x1);
                const uint32_t src_off_y = static_cast<uint32_t>(clipped.y1 - dsc->src_area->y1);
                const uint32_t dst_off_x = static_cast<uint32_t>(clipped.x1 - layer->buf_area.x1);
                const uint32_t dst_off_y = static_cast<uint32_t>(clipped.y1 - layer->buf_area.y1);

                if (src_off_x + cw <= src_pic_w && src_off_y + ch <= src_area_h) {
                    ppa_blend_oper_config_t cfg{};
                    cfg.in_bg.buffer = bg_buf;
                    cfg.in_bg.pic_w = static_cast<uint32_t>(bg_w);
                    cfg.in_bg.pic_h = static_cast<uint32_t>(bg_h);
                    cfg.in_bg.block_w = cw;
                    cfg.in_bg.block_h = ch;
                    cfg.in_bg.block_offset_x = dst_off_x;
                    cfg.in_bg.block_offset_y = dst_off_y;
                    cfg.in_bg.blend_cm = PPA_BLEND_COLOR_MODE_RGB565;

                    cfg.in_fg.buffer = dsc->src_buf;
                    cfg.in_fg.pic_w = src_pic_w;
                    cfg.in_fg.pic_h = src_area_h;
                    cfg.in_fg.block_w = cw;
                    cfg.in_fg.block_h = ch;
                    cfg.in_fg.block_offset_x = src_off_x;
                    cfg.in_fg.block_offset_y = src_off_y;
                    cfg.in_fg.blend_cm = (dsc->src_color_format == LV_COLOR_FORMAT_ARGB8888)
                                             ? PPA_BLEND_COLOR_MODE_ARGB8888
                                             : PPA_BLEND_COLOR_MODE_RGB565;

                    cfg.out.buffer = bg_buf;
                    cfg.out.buffer_size = layer->draw_buf->data_size;
                    cfg.out.pic_w = static_cast<uint32_t>(bg_w);
                    cfg.out.pic_h = static_cast<uint32_t>(bg_h);
                    cfg.out.block_offset_x = dst_off_x;
                    cfg.out.block_offset_y = dst_off_y;
                    cfg.out.blend_cm = PPA_BLEND_COLOR_MODE_RGB565;

                    if (dsc->src_color_format == LV_COLOR_FORMAT_ARGB8888) {
                        cfg.bg_alpha_update_mode = PPA_ALPHA_FIX_VALUE;
                        cfg.bg_alpha_fix_val = LV_OPA_COVER;
                        if (dsc->opa >= LV_OPA_MAX) {
                            cfg.fg_alpha_update_mode = PPA_ALPHA_NO_CHANGE;
                        } else {
                            cfg.fg_alpha_update_mode = PPA_ALPHA_SCALE;
                            cfg.fg_alpha_scale_ratio = static_cast<float>(dsc->opa) / 255.0f;
                        }
                    } else {
                        const uint8_t fg_a = (dsc->opa >= LV_OPA_MAX) ? 255u : static_cast<uint8_t>(dsc->opa);
                        cfg.bg_alpha_update_mode = PPA_ALPHA_FIX_VALUE;
                        cfg.bg_alpha_fix_val = static_cast<uint8_t>(255u - fg_a);
                        cfg.fg_alpha_update_mode = PPA_ALPHA_FIX_VALUE;
                        cfg.fg_alpha_fix_val = fg_a;
                    }
                    cfg.mode = PPA_TRANS_MODE_BLOCKING;

                    const int64_t t0 = esp_timer_get_time();
                    if (ppa_do_blend(s_blend_client, &cfg) == ESP_OK) {
                        s_blends.fetch_add(1, std::memory_order_relaxed);
                        s_hw_us.fetch_add(static_cast<uint64_t>(esp_timer_get_time() - t0), std::memory_order_relaxed);
                        return;
                    }
                    s_fallbacks.fetch_add(1, std::memory_order_relaxed);
                }
            }
        }
    }

    sw_fallback_rgb565(t, dsc, block_area);
}

inline lv_draw_sw_custom_blend_handler_t s_handler{
    .dest_cf = LV_COLOR_FORMAT_RGB565,
    .handler = blend_handler_rgb565,
};

} // namespace detail

inline void install(lv_display_t *disp)
{
    if (detail::s_installed || !disp || lv_display_get_color_format(disp) != LV_COLOR_FORMAT_RGB565) {
        return;
    }
    size_t align = 0;
    if (esp_cache_get_alignment(MALLOC_CAP_SPIRAM, &align) == ESP_OK && align > 0) {
        detail::s_ext_align = align;
    }
    align = 0;
    if (esp_cache_get_alignment(MALLOC_CAP_INTERNAL, &align) == ESP_OK && align > 0) {
        detail::s_int_align = align;
    }

    ppa_client_config_t fill_cfg{};
    fill_cfg.oper_type = PPA_OPERATION_FILL;
    fill_cfg.max_pending_trans_num = 1;
    fill_cfg.data_burst_length = PPA_DATA_BURST_LENGTH_64;

    ppa_client_config_t blend_cfg{};
    blend_cfg.oper_type = PPA_OPERATION_BLEND;
    blend_cfg.max_pending_trans_num = 1;
    blend_cfg.data_burst_length = PPA_DATA_BURST_LENGTH_64;

    const esp_err_t ferr = ppa_register_client(&fill_cfg, &detail::s_fill_client);
    const esp_err_t berr = ppa_register_client(&blend_cfg, &detail::s_blend_client);
    if (ferr != ESP_OK && berr != ESP_OK) {
        ESP_LOGW("UI_PERF", "LVGL PPA clients unavailable (fill=%s blend=%s)",
                 esp_err_to_name(ferr), esp_err_to_name(berr));
        return;
    }
    if (!lv_draw_sw_register_blend_handler(&detail::s_handler)) {
        ESP_LOGW("UI_PERF", "Failed to register LVGL PPA custom blend handler");
        if (detail::s_fill_client) {
            ppa_unregister_client(detail::s_fill_client);
            detail::s_fill_client = nullptr;
        }
        if (detail::s_blend_client) {
            ppa_unregister_client(detail::s_blend_client);
            detail::s_blend_client = nullptr;
        }
        return;
    }
    detail::s_installed = true;
    ESP_LOGI("UI_PERF", "LVGL HW PPA ready (fill=%d blend=%d burst=64B align=%u/%u)",
             detail::s_fill_client != nullptr, detail::s_blend_client != nullptr,
             static_cast<unsigned>(detail::s_ext_align), static_cast<unsigned>(detail::s_int_align));
}

inline Stats take_stats()
{
    Stats out{};
    out.fills = detail::s_fills.exchange(0, std::memory_order_relaxed);
    out.blends = detail::s_blends.exchange(0, std::memory_order_relaxed);
    out.fallbacks = detail::s_fallbacks.exchange(0, std::memory_order_relaxed);
    out.hw_us = detail::s_hw_us.exchange(0, std::memory_order_relaxed);
    return out;
}

#else

inline void install(lv_display_t *) {}
inline Stats take_stats() { return {}; }

#endif

} // namespace vocat_ppa_accel
