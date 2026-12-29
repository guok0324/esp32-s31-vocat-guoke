#pragma once

#include <stdint.h>
#include "lvgl.h"

#ifdef __cplusplus
extern "C" {
#endif

/**
 * PSRAM-backed A8 glyph bitmap cache wrapper for LVGL fmt_txt fonts.
 * Eliminates repeated per-frame RLE decompression and 4bpp unpacking with
 * zero internal SRAM allocation.
 */
const void *vocat_font_get_bitmap_cached(lv_font_glyph_dsc_t *g_dsc, lv_draw_buf_t *draw_buf);

void vocat_font_cache_stats(uint32_t *hits, uint32_t *misses);

#ifdef __cplusplus
}
#endif
