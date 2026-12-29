#include "font_glyph_cache.h"

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>

#include "esp_heap_caps.h"
#include "esp_log.h"

#define VOCAT_GLYPH_CACHE_SETS      128u
#define VOCAT_GLYPH_CACHE_WAYS      4u
#define VOCAT_GLYPH_CACHE_SLOTS     (VOCAT_GLYPH_CACHE_SETS * VOCAT_GLYPH_CACHE_WAYS)
#define VOCAT_GLYPH_MAX_BYTES       1024u

typedef struct {
    const lv_font_t *font;
    uint32_t gid;
    uint32_t last_used;
    lv_draw_buf_t draw_buf;
} vocat_glyph_slot_t;

static vocat_glyph_slot_t *s_slots = NULL;
static uint8_t *s_pixel_pool = NULL;
static bool s_init_attempted = false;
static uint32_t s_clock = 0;
static uint32_t s_hits = 0;
static uint32_t s_misses = 0;

static bool ensure_cache_ready(void)
{
    if (s_slots != NULL && s_pixel_pool != NULL) {
        return true;
    }
    if (s_init_attempted) {
        return false;
    }
    s_init_attempted = true;

    const size_t meta_bytes = VOCAT_GLYPH_CACHE_SLOTS * sizeof(vocat_glyph_slot_t);
    const size_t pool_bytes = VOCAT_GLYPH_CACHE_SLOTS * VOCAT_GLYPH_MAX_BYTES;
    vocat_glyph_slot_t *slots = (vocat_glyph_slot_t *)heap_caps_calloc(
        VOCAT_GLYPH_CACHE_SLOTS, sizeof(vocat_glyph_slot_t), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    uint8_t *pool = (uint8_t *)heap_caps_aligned_alloc(
        64, pool_bytes, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!slots || !pool) {
        if (slots) heap_caps_free(slots);
        if (pool) heap_caps_free(pool);
        ESP_LOGW("FontCache", "PSRAM glyph cache alloc failed (%u + %u B), falling back to SW",
                 (unsigned)meta_bytes, (unsigned)pool_bytes);
        return false;
    }
    s_slots = slots;
    s_pixel_pool = pool;
    ESP_LOGI("FontCache", "PSRAM A8 glyph cache ready (%u slots = %u KB, 0 B SRAM)",
             (unsigned)VOCAT_GLYPH_CACHE_SLOTS, (unsigned)((meta_bytes + pool_bytes) / 1024u));
    return true;
}

const void *vocat_font_get_bitmap_cached(lv_font_glyph_dsc_t *g_dsc, lv_draw_buf_t *draw_buf)
{
    if (!g_dsc || !g_dsc->resolved_font || !g_dsc->resolved_font->dsc || g_dsc->req_raw_bitmap) {
        return lv_font_get_bitmap_fmt_txt(g_dsc, draw_buf);
    }

    const lv_font_t *font = g_dsc->resolved_font;
    const lv_font_fmt_txt_dsc_t *fdsc = (const lv_font_fmt_txt_dsc_t *)font->dsc;
    const uint32_t gid = g_dsc->gid.index;
    if (!gid) {
        return NULL;
    }

    const lv_font_fmt_txt_glyph_dsc_t *gdsc = &fdsc->glyph_dsc[gid];
    if (gdsc->box_w == 0 || gdsc->box_h == 0) {
        return NULL;
    }

    const uint32_t stride_out = lv_draw_buf_width_to_stride(gdsc->box_w, LV_COLOR_FORMAT_A8);
    const uint32_t needed = stride_out * gdsc->box_h;
    if (needed == 0 || needed > VOCAT_GLYPH_MAX_BYTES || !ensure_cache_ready()) {
        return lv_font_get_bitmap_fmt_txt(g_dsc, draw_buf);
    }

    uint32_t h = (((uint32_t)(uintptr_t)font) >> 3) * 2654435761u ^ (gid * 2246822519u);
    const uint32_t set_base = ((h ^ (h >> 16)) & (VOCAT_GLYPH_CACHE_SETS - 1u)) * VOCAT_GLYPH_CACHE_WAYS;

    uint32_t victim_idx = set_base;
    uint32_t victim_used = UINT32_MAX;

    for (uint32_t w = 0; w < VOCAT_GLYPH_CACHE_WAYS; ++w) {
        const uint32_t idx = set_base + w;
        vocat_glyph_slot_t *slot = &s_slots[idx];
        if (slot->font == font && slot->gid == gid) {
            slot->last_used = ++s_clock;
            ++s_hits;
            return &slot->draw_buf;
        }
        if (slot->last_used < victim_used) {
            victim_used = slot->last_used;
            victim_idx = idx;
        }
    }

    vocat_glyph_slot_t *slot = &s_slots[victim_idx];
    uint8_t *slot_pixels = s_pixel_pool + ((size_t)victim_idx * VOCAT_GLYPH_MAX_BYTES);
    if (lv_draw_buf_init(&slot->draw_buf, gdsc->box_w, gdsc->box_h, LV_COLOR_FORMAT_A8,
                         stride_out, slot_pixels, VOCAT_GLYPH_MAX_BYTES) != LV_RESULT_OK) {
        return lv_font_get_bitmap_fmt_txt(g_dsc, draw_buf);
    }

    const void *decoded = lv_font_get_bitmap_fmt_txt(g_dsc, &slot->draw_buf);
    if (!decoded) {
        slot->font = NULL;
        slot->gid = 0;
        slot->last_used = 0;
        return NULL;
    }

    slot->font = font;
    slot->gid = gid;
    slot->last_used = ++s_clock;
    ++s_misses;
    return &slot->draw_buf;
}

void vocat_font_cache_stats(uint32_t *hits, uint32_t *misses)
{
    if (hits) *hits = s_hits;
    if (misses) *misses = s_misses;
}
