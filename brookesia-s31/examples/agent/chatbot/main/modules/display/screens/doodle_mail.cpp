/*
 * SPDX-FileCopyrightText: 2026 Espressif Systems (Shanghai) CO LTD
 *
 * SPDX-License-Identifier: CC0-1.0
 */
#include "modules/display/screens/doodle_mail.hpp"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>

#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "src/misc/cache/instance/lv_image_cache.h"

#include "modules/cloud/cloud_client.hpp"
#include "modules/display/display.hpp"
#include "modules/display/screens/common.hpp"
#include "modules/display/screens/game_assets.hpp"
#include "modules/display/ui/ui_theme.hpp"
#include "modules/hardware/status_led.hpp"

LV_FONT_DECLARE(font_ui_14);
LV_FONT_DECLARE(font_ui_20);
LV_FONT_DECLARE(font_icons);

namespace {

constexpr const char *TAG = "DoodleMail";
constexpr int kScr = 360;
constexpr int kThumb = 40;
constexpr int kMaxThumbs = 8;

constexpr int kHeroW = 220;
constexpr int kHeroH = 176;

int32_t active_mail_generation()
{
    const auto snap = watch_cloud::CloudClient::get_instance().snapshot();
    return snap.bound && !snap.unbind_pending ? snap.binding_generation : -1;
}

/* Segoe MDL2 U+E715 Mail glyph (already compiled in font_icons.c 0xE700..0xE77F). */
#define WI_MAIL_ICON "\xEE\x9C\x95"

inline lv_color_t col(uint32_t hex) { return watch_ui::lv_col(hex); }
inline float norm_to_px(uint8_t v, int dim) { return (static_cast<float>(v) / 255.0f) * static_cast<float>(dim - 1); }
inline uint8_t px_to_norm(int px) { return static_cast<uint8_t>(std::clamp((px * 255 + 179) / 359, 0, 255)); }

inline uint16_t pack565_rgb(uint32_t r, uint32_t g, uint32_t b)
{
    if (r > 255u) r = 255u;
    if (g > 255u) g = 255u;
    if (b > 255u) b = 255u;
    return static_cast<uint16_t>(((r & 0xF8u) << 8) | ((g & 0xFCu) << 3) | (b >> 3));
}

/* Per-channel MAX compositing so outer luminous glow NEVER darkens existing bright strokes. */
inline uint16_t lighten565(uint16_t dst, uint16_t src)
{
    const uint16_t r = std::max<uint16_t>(dst & 0xF800u, src & 0xF800u);
    const uint16_t g = std::max<uint16_t>(dst & 0x07E0u, src & 0x07E0u);
    const uint16_t b = std::max<uint16_t>(dst & 0x001Fu, src & 0x001Fu);
    return static_cast<uint16_t>(r | g | b);
}

/* Saturating additive RGB565 blend for optical light ripples and translucent specular seams. */
inline uint16_t add_sat565(uint16_t dst, uint8_t ar, uint8_t ag, uint8_t ab)
{
    const uint32_t dr = ((dst >> 11) & 0x1Fu) * 255u / 31u;
    const uint32_t dg = ((dst >> 5) & 0x3Fu) * 255u / 63u;
    const uint32_t db = (dst & 0x1Fu) * 255u / 31u;
    return pack565_rgb(dr + ar, dg + ag, db + ab);
}

/* Signed-distance luminous capsule: round caps, 1px AA core, smooth OLED outer halo via MAX blend. */
void draw_glow_seg(uint16_t *buf, int dim, float x0, float y0, float x1, float y1,
                   uint8_t color_idx, uint8_t width_idx, int &min_x, int &min_y, int &max_x, int &max_y)
{
    static constexpr float kCoreRadii[3] = {2.1f, 3.85f, 6.0f}; /* Exact parity with Cloud WIDTHS [4, 7.5, 12] */
    const uint32_t hex = watch_doodle::kPaletteHex[color_idx & 7u];
    const uint8_t cr = static_cast<uint8_t>((hex >> 16) & 0xFFu);
    const uint8_t cg = static_cast<uint8_t>((hex >> 8) & 0xFFu);
    const uint8_t cb = static_cast<uint8_t>(hex & 0xFFu);
    const uint16_t core565 = pack565_rgb(cr, cg, cb);

    const float scale = static_cast<float>(dim) / 360.0f;
    const float r_core = std::max(0.85f, kCoreRadii[std::min<uint8_t>(width_idx, 2u)] * scale);
    const float r_glow = r_core * 2.25f;
    const float r_core_in = std::max(0.0f, r_core - 0.5f);
    const float r_core_out = r_core + 0.5f;
    const float r_core_in_sq = r_core_in * r_core_in;
    const float r_core_out_sq = r_core_out * r_core_out;
    const float r_glow_sq = r_glow * r_glow;
    const float glow_span = std::max(0.5f, r_glow - r_core);
    const float inv_glow_span = 32.0f / glow_span;

    uint16_t glow_lut[33];
    for (int k = 0; k <= 32; ++k) {
        const float u = static_cast<float>(k) / 32.0f;
        const float a = 0.36f * u * u;
        glow_lut[k] = pack565_rgb(static_cast<uint32_t>(cr * a + 0.5f),
                                  static_cast<uint32_t>(cg * a + 0.5f),
                                  static_cast<uint32_t>(cb * a + 0.5f));
    }

    const float dx = x1 - x0;
    const float dy = y1 - y0;
    const float len2 = dx * dx + dy * dy;
    const float inv_len2 = (len2 > 1e-4f) ? (1.0f / len2) : 0.0f;

    const int pad = static_cast<int>(std::ceil(r_glow)) + 1;
    const int bx0 = std::max(0, static_cast<int>(std::floor(std::min(x0, x1))) - pad);
    const int by0 = std::max(0, static_cast<int>(std::floor(std::min(y0, y1))) - pad);
    const int bx1 = std::min(dim - 1, static_cast<int>(std::ceil(std::max(x0, x1))) + pad);
    const int by1 = std::min(dim - 1, static_cast<int>(std::ceil(std::max(y0, y1))) + pad);

    for (int y = by0; y <= by1; ++y) {
        const float py = static_cast<float>(y) - y0;
        uint16_t *row = buf + y * dim;
        for (int x = bx0; x <= bx1; ++x) {
            const float px = static_cast<float>(x) - x0;
            float t = (len2 > 1e-4f) ? ((px * dx + py * dy) * inv_len2) : 0.0f;
            if (t < 0.0f) t = 0.0f;
            else if (t > 1.0f) t = 1.0f;
            const float rx = px - dx * t;
            const float ry = py - dy * t;
            const float d2 = rx * rx + ry * ry;
            if (d2 >= r_glow_sq) continue;

            if (d2 <= r_core_in_sq) {
                row[x] = core565;
            } else if (d2 < r_core_out_sq) {
                const float d = std::sqrt(d2);
                const float cov = std::clamp(r_core_out - d, 0.0f, 1.0f);
                const uint16_t base = lighten565(row[x], glow_lut[32]);
                row[x] = game_assets::blend565(base, core565, static_cast<uint8_t>(cov * 255.0f + 0.5f));
            } else {
                const float d = std::sqrt(d2);
                const int k = std::clamp(static_cast<int>((r_glow - d) * inv_glow_span), 0, 32);
                if (k > 0) row[x] = lighten565(row[x], glow_lut[k]);
            }
        }
    }

    min_x = std::min(min_x, bx0);
    min_y = std::min(min_y, by0);
    max_x = std::max(max_x, bx1);
    max_y = std::max(max_y, by1);
}

void draw_pen_tip_spark(uint16_t *buf, float tip_x, float tip_y, uint32_t hex)
{
    const int cx = std::clamp(static_cast<int>(tip_x + 0.5f), 0, kScr - 1);
    const int cy = std::clamp(static_cast<int>(tip_y + 0.5f), 0, kScr - 1);
    const float tr = static_cast<float>((hex >> 16) & 0xFFu) * 0.55f + 255.0f * 0.45f;
    const float tg = static_cast<float>((hex >> 8) & 0xFFu) * 0.55f + 255.0f * 0.45f;
    const float tb = static_cast<float>(hex & 0xFFu) * 0.55f + 255.0f * 0.45f;

    for (int dy = -8; dy <= 8; ++dy) {
        const int py = cy + dy;
        if (py < 0 || py >= kScr) continue;
        uint16_t *row = buf + py * kScr;
        const float fy = static_cast<float>(py) - tip_y;
        for (int dx = -8; dx <= 8; ++dx) {
            const int px = cx + dx;
            if (px < 0 || px >= kScr) continue;
            const float fx = static_cast<float>(px) - tip_x;
            const float d2 = fx * fx + fy * fy;
            if (d2 >= 64.0f) continue;
            const float d = std::sqrt(d2);
            if (d <= 2.2f) {
                row[px] = 0xFFFFu;
            } else {
                const float u = std::clamp(1.0f - (d - 2.2f) / 5.8f, 0.0f, 1.0f);
                const float a = u * u * 0.85f;
                const uint16_t spark = pack565_rgb(static_cast<uint32_t>(tr * a + 0.5f),
                                                   static_cast<uint32_t>(tg * a + 0.5f),
                                                   static_cast<uint32_t>(tb * a + 0.5f));
                row[px] = lighten565(row[px], spark);
            }
        }
    }
}

/* ==================== APPLE WATCH-GRADE NATIVE AA ENVELOPE HERO ==================== */
inline float sd_round_box(float px, float py, float bx, float by, float r)
{
    const float qx = std::fabs(px) - bx + r;
    const float qy = std::fabs(py) - by + r;
    const float ox = std::max(qx, 0.0f);
    const float oy = std::max(qy, 0.0f);
    return std::hypotf(ox, oy) + std::min(std::max(qx, qy), 0.0f) - r;
}

inline float dist_seg(float px, float py, float ax, float ay, float bx, float by)
{
    const float dx = bx - ax, dy = by - ay;
    const float l2 = dx * dx + dy * dy;
    float t = (l2 > 1e-4f) ? (((px - ax) * dx + (py - ay) * dy) / l2) : 0.0f;
    t = std::clamp(t, 0.0f, 1.0f);
    return std::hypotf(px - (ax + dx * t), py - (ay + dy * t));
}

void draw_aa_ring_add(uint16_t *buf, float cx, float cy, float radius, float half_w,
                      float r8, float g8, float b8, float alpha)
{
    if (alpha <= 0.008f || radius <= 1.0f) return;
    const float r_out = radius + half_w + 1.0f;
    const float r_in = std::max(0.0f, radius - half_w - 1.0f);
    const float r_out_sq = r_out * r_out;
    const float r_in_sq = r_in * r_in;
    const int x0 = std::max(0, static_cast<int>(std::floor(cx - r_out)));
    const int x1 = std::min(kHeroW - 1, static_cast<int>(std::ceil(cx + r_out)));
    const int y0 = std::max(0, static_cast<int>(std::floor(cy - r_out)));
    const int y1 = std::min(kHeroH - 1, static_cast<int>(std::ceil(cy + r_out)));
    for (int y = y0; y <= y1; ++y) {
        const float dy = static_cast<float>(y) - cy;
        uint16_t *row = buf + y * kHeroW;
        for (int x = x0; x <= x1; ++x) {
            const float dx = static_cast<float>(x) - cx;
            const float d2 = dx * dx + dy * dy;
            if (d2 > r_out_sq || d2 < r_in_sq) continue;
            const float d = std::fabs(std::sqrt(d2) - radius);
            const float cov = std::clamp(1.0f - (d - half_w), 0.0f, 1.0f) * alpha;
            if (cov > 0.01f) {
                row[x] = add_sat565(row[x],
                                    static_cast<uint8_t>(r8 * cov + 0.5f),
                                    static_cast<uint8_t>(g8 * cov + 0.5f),
                                    static_cast<uint8_t>(b8 * cov + 0.5f));
            }
        }
    }
}

void render_incoming_hero(uint16_t *buf, float t_sec, float open_p, uint32_t accent_hex)
{
    std::fill_n(buf, kHeroW * kHeroH, static_cast<uint16_t>(0x0000));

    /* Refined optical OLED tint: 62% letter ink + 38% pure porcelain white (never harsh neon) */
    const float ar = static_cast<float>((accent_hex >> 16) & 0xFFu);
    const float ag = static_cast<float>((accent_hex >> 8) & 0xFFu);
    const float ab = static_cast<float>(accent_hex & 0xFFu);
    const float tr = ar * 0.62f + 255.0f * 0.38f;
    const float tg = ag * 0.62f + 255.0f * 0.38f;
    const float tb = ab * 0.62f + 255.0f * 0.38f;

    /* Platinum-tinted ripple color: 75% Apple silver-white + 25% letter hue */
    const float rr = 245.0f * 0.75f + tr * 0.25f;
    const float rg = 245.0f * 0.75f + tg * 0.25f;
    const float rb = 250.0f * 0.75f + tb * 0.25f;

    const float open_ease = 1.0f - (1.0f - open_p) * (1.0f - open_p) * (1.0f - open_p);
    const float breathe = 0.5f + 0.5f * std::sin(t_sec * 2.2f);

    /* Apple watchOS damped entrance spring + sub-pixel silky idle levitation */
    float scale = (t_sec < 0.90f)
        ? (1.0f - 0.54f * std::exp(-6.8f * t_sec) * std::cos(9.6f * t_sec))
        : 1.0f;
    scale *= (1.0f + open_ease * 0.05f);
    const float rise = (t_sec < 0.90f) ? (14.0f * std::exp(-7.2f * t_sec)) : 0.0f;
    const float lev_blend = std::clamp((t_sec - 0.30f) * 2.0f, 0.0f, 1.0f) * (1.0f - open_ease);
    const float lev = lev_blend * 2.5f * std::sin((t_sec - 0.30f) * 2.15f);

    const float ecx = static_cast<float>(kHeroW) * 0.5f;
    const float ecy = 96.0f + rise + lev + open_ease * 10.0f;

    /* 1. Subtle ambient OLED reflection behind envelope (swells warmly when unsealing) */
    const float aura_r = 70.0f + open_ease * 20.0f;
    const float aura_r_sq = aura_r * aura_r;
    const float inv_aura_r = 1.0f / aura_r;
    const float aura_peak = ((0.11f + 0.045f * breathe) * (1.0f - open_ease) + 0.50f * open_ease) *
                            std::min(1.0f, t_sec * 2.8f);
    const int ax0 = std::max(0, static_cast<int>(ecx - aura_r));
    const int ax1 = std::min(kHeroW - 1, static_cast<int>(ecx + aura_r));
    const int ay0 = std::max(0, static_cast<int>(ecy - aura_r));
    const int ay1 = std::min(kHeroH - 1, static_cast<int>(ecy + aura_r));
    for (int y = ay0; y <= ay1; ++y) {
        const float dy = static_cast<float>(y) - ecy;
        uint16_t *row = buf + y * kHeroW;
        for (int x = ax0; x <= ax1; ++x) {
            const float dx = static_cast<float>(x) - ecx;
            const float d2 = dx * dx + dy * dy;
            if (d2 >= aura_r_sq) continue;
            const float u = 1.0f - std::sqrt(d2) * inv_aura_r;
            const float w = aura_peak * u * u;
            row[x] = pack565_rgb(static_cast<uint32_t>(tr * w + 0.5f),
                                 static_cast<uint32_t>(tg * w + 0.5f),
                                 static_cast<uint32_t>(tb * w + 0.5f));
        }
    }

    /* 2. Concentric watchOS hairline light ripples (arrival pair + calm 2.8s idle pulse) */
    auto draw_wave = [&](float start_t, float dur, float peak_a) {
        if (t_sec < start_t || t_sec > start_t + dur) return;
        const float p = (t_sec - start_t) / dur;
        const float ep = 1.0f - (1.0f - p) * (1.0f - p) * (1.0f - p);
        const float r = 32.0f + ep * 52.0f;
        const float a = peak_a * (1.0f - p) * (1.0f - p) * (1.0f - open_ease);
        draw_aa_ring_add(buf, ecx, ecy, r, 0.75f, rr, rg, rb, a);
    };
    draw_wave(0.04f, 1.15f, 0.42f);
    draw_wave(0.28f, 1.20f, 0.28f);
    if (open_p <= 0.001f && t_sec > 2.2f) {
        const float cyc = std::fmod(t_sec - 2.2f, 2.8f);
        if (cyc < 1.25f) {
            const float p = cyc / 1.25f;
            const float ep = 1.0f - (1.0f - p) * (1.0f - p) * (1.0f - p);
            draw_aa_ring_add(buf, ecx, ecy, 36.0f + ep * 48.0f, 0.70f, rr, rg, rb, 0.24f * (1.0f - p) * (1.0f - p));
        }
    }
    if (open_p > 0.01f) {
        const float r = 24.0f + open_ease * 64.0f;
        draw_aa_ring_add(buf, ecx, ecy - 8.0f, r, 0.95f, tr, tg, tb, 0.46f * (1.0f - open_ease * 0.65f));
    }

    /* 3. Four subtle drifting OLED light motes */
    static constexpr float kMoteAng[4] = {-2.45f, -0.68f, 0.55f, 2.52f};
    static constexpr float kMotePh[4]  = {0.0f, 1.6f, 3.1f, 4.7f};
    for (int i = 0; i < 4; ++i) {
        const float cyc = std::fmod(t_sec * 0.42f + kMotePh[i] * 0.16f, 1.0f);
        const float fade = std::sin(cyc * 3.14159f) * (1.0f - open_ease) * std::min(1.0f, t_sec * 2.0f);
        if (fade < 0.04f) continue;
        const float rad = 54.0f + cyc * 24.0f;
        const float mx = ecx + std::cos(kMoteAng[i] + 0.12f * std::sin(t_sec + i)) * rad;
        const float my = ecy + std::sin(kMoteAng[i]) * (rad * 0.74f) - cyc * 6.0f;
        const int ix0 = std::max(0, static_cast<int>(mx) - 3);
        const int ix1 = std::min(kHeroW - 1, static_cast<int>(mx) + 3);
        const int iy0 = std::max(0, static_cast<int>(my) - 3);
        const int iy1 = std::min(kHeroH - 1, static_cast<int>(my) + 3);
        for (int y = iy0; y <= iy1; ++y) {
            uint16_t *row = buf + y * kHeroW;
            for (int x = ix0; x <= ix1; ++x) {
                const float d = std::hypotf(static_cast<float>(x) - mx, static_cast<float>(y) - my);
                if (d >= 2.6f) continue;
                const float u = 1.0f - d / 2.6f;
                const float w = u * u * fade * 0.55f;
                row[x] = add_sat565(row[x],
                                    static_cast<uint8_t>(rr * w + 0.5f),
                                    static_cast<uint8_t>(rg * w + 0.5f),
                                    static_cast<uint8_t>(rb * w + 0.5f));
            }
        }
    }

    /* 4. Sculpted WatchOS Brushed-Titanium Envelope + Articulated V-Flap */
    const float hw = 56.0f * scale;
    const float hh = 37.0f * scale;
    const float rad = 13.0f * scale;
    const float hinge_lx = ecx - hw + 5.0f * scale;
    const float hinge_rx = ecx + hw - 5.0f * scale;
    const float hinge_y  = ecy - hh + 2.5f * scale;
    const float apex_y   = (ecy + 7.5f * scale) - open_ease * (hh * 2.15f);
    const float inv_half_hinge = 1.0f / std::max(1.0f, ecx - hinge_lx);

    /* 4A. When flap flips upward above top hinge during unseal, draw unfolded lid behind body */
    if (apex_y < hinge_y - 1.0f) {
        const int ux0 = std::max(0, static_cast<int>(std::floor(hinge_lx)) - 2);
        const int ux1 = std::min(kHeroW - 1, static_cast<int>(std::ceil(hinge_rx)) + 2);
        const int uy0 = std::max(0, static_cast<int>(std::floor(apex_y)) - 2);
        const int uy1 = std::min(kHeroH - 1, static_cast<int>(std::ceil(hinge_y)) + 1);
        for (int y = uy0; y <= uy1; ++y) {
            uint16_t *row = buf + y * kHeroW;
            const float fy = static_cast<float>(y);
            for (int x = ux0; x <= ux1; ++x) {
                const float fx = static_cast<float>(x);
                const float t_edge = std::fabs(fx - ecx) * inv_half_hinge;
                if (t_edge > 1.04f) continue;
                const float top_line = apex_y + (hinge_y - apex_y) * t_edge;
                const float d_in = fy - top_line;
                if (d_in < -1.0f) continue;
                const float cov = std::clamp(d_in + 0.5f, 0.0f, 1.0f);
                const float rim = std::clamp(1.25f - std::fabs(d_in), 0.0f, 1.0f);
                const uint16_t lid_col = pack565_rgb(
                    static_cast<uint32_t>(30.0f + rim * 105.0f),
                    static_cast<uint32_t>(33.0f + rim * 110.0f),
                    static_cast<uint32_t>(42.0f + rim * 124.0f));
                row[x] = game_assets::blend565(row[x], lid_col, static_cast<uint8_t>(cov * 255.0f + 0.5f));
            }
        }
    }

    /* 4B. Rounded-Rect Frosted Titanium Body + Lower Folds + Closed Front V-Flap */
    const int ex0 = std::max(0, static_cast<int>(std::floor(ecx - hw)) - 2);
    const int ex1 = std::min(kHeroW - 1, static_cast<int>(std::ceil(ecx + hw)) + 2);
    const int ey0 = std::max(0, static_cast<int>(std::floor(ecy - hh)) - 2);
    const int ey1 = std::min(kHeroH - 1, static_cast<int>(std::ceil(ecy + hh)) + 2);
    const float inv_2hh = 1.0f / std::max(1.0f, 2.0f * hh);
    const float bl_x = ecx - hw + 8.0f * scale, bl_y = ecy + hh - 5.0f * scale;
    const float br_x = ecx + hw - 8.0f * scale, br_y = ecy + hh - 5.0f * scale;
    const float ml_x = ecx - 13.0f * scale,     ml_y = ecy + 3.0f * scale;
    const float mr_x = ecx + 13.0f * scale,     mr_y = ecy + 3.0f * scale;

    for (int y = ey0; y <= ey1; ++y) {
        uint16_t *row = buf + y * kHeroW;
        const float fy = static_cast<float>(y);
        const float v_norm = std::clamp((fy - (ecy - hh)) * inv_2hh, 0.0f, 1.0f);
        for (int x = ex0; x <= ex1; ++x) {
            const float fx = static_cast<float>(x);
            const float d = sd_round_box(fx - ecx, fy - ecy, hw, hh, rad);
            if (d > 0.7f) continue;

            const float cov = std::clamp(0.5f - d, 0.0f, 1.0f);
            /* Brushed obsidian-titanium vertical body tone */
            float r = 38.0f - v_norm * 15.0f;
            float g = 41.0f - v_norm * 16.0f;
            float b = 51.0f - v_norm * 19.0f;

            /* Subtle lower diagonal pocket creases */
            const float dl = dist_seg(fx, fy, bl_x, bl_y, ml_x, ml_y);
            const float dr = dist_seg(fx, fy, br_x, br_y, mr_x, mr_y);
            const float fold_d = std::min(dl, dr);
            if (fold_d < 1.3f) {
                const float fa = (1.3f - fold_d) * 0.45f;
                r += 24.0f * fa;
                g += 26.0f * fa;
                b += 34.0f * fa;
            }

            /* Radiant letter light glowing out from inside the opened envelope cavity */
            if (open_ease > 0.02f) {
                const float cd = std::hypotf((fx - ecx) * 0.85f, (fy - (ecy - hh * 0.35f)) * 1.15f);
                const float cu = std::clamp(1.0f - cd / (hw * 1.05f), 0.0f, 1.0f);
                const float cg = cu * cu * open_ease * 0.78f;
                r += tr * cg;
                g += tg * cg;
                b += tb * cg;
            }

            /* Closed front triangular V-flap shading, drop shadow & living ink seam */
            if (apex_y >= hinge_y) {
                const float t_edge = std::min(1.0f, std::fabs(fx - ecx) * inv_half_hinge);
                const float y_v = hinge_y + (apex_y - hinge_y) * (1.0f - t_edge);
                const float dv = fy - y_v; /* <0 inside flap, >0 below flap */
                if (dv <= 0.5f) {
                    const float flap_cov = std::clamp(0.5f - dv, 0.0f, 1.0f);
                    const float fr = 48.0f - v_norm * 10.0f;
                    const float fg = 52.0f - v_norm * 11.0f;
                    const float fb = 65.0f - v_norm * 13.0f;
                    r = r * (1.0f - flap_cov) + fr * flap_cov;
                    g = g * (1.0f - flap_cov) + fg * flap_cov;
                    b = b * (1.0f - flap_cov) + fb * flap_cov;
                } else if (dv < 4.5f) {
                    /* Soft 3D contact shadow under V-flap */
                    const float sh = (1.0f - dv / 4.5f) * 0.42f;
                    r *= (1.0f - sh);
                    g *= (1.0f - sh);
                    b *= (1.0f - sh);
                }

                /* Crisp specular crease line + living luminous seam along V-fold */
                const float edge_d = std::min(dist_seg(fx, fy, hinge_lx, hinge_y, ecx, apex_y),
                                              dist_seg(fx, fy, hinge_rx, hinge_y, ecx, apex_y));
                if (edge_d < 3.6f) {
                    const float su = 1.0f - edge_d / 3.6f;
                    const float seam = su * su * (0.18f + 0.14f * breathe) * (1.0f - open_ease);
                    r += tr * seam;
                    g += tg * seam;
                    b += tb * seam;
                }
                if (edge_d < 1.25f) {
                    const float line_a = (1.25f - edge_d) * 0.72f;
                    r += (138.0f - r) * line_a;
                    g += (146.0f - g) * line_a;
                    b += (168.0f - b) * line_a;
                }
            }

            /* Overhead watch-glass specular platinum rim around rounded squircle */
            if (d > -1.45f) {
                const float rim_a = std::clamp((d + 1.45f) / 1.45f, 0.0f, 1.0f);
                const float top_lit = 1.0f - v_norm * 0.68f;
                const float rim_r = 56.0f + 104.0f * top_lit;
                const float rim_g = 60.0f + 108.0f * top_lit;
                const float rim_b = 74.0f + 116.0f * top_lit;
                r = r * (1.0f - rim_a) + rim_r * rim_a;
                g = g * (1.0f - rim_a) + rim_g * rim_a;
                b = b * (1.0f - rim_a) + rim_b * rim_a;
            }

            const uint16_t px565 = pack565_rgb(static_cast<uint32_t>(std::max(0.0f, r)),
                                               static_cast<uint32_t>(std::max(0.0f, g)),
                                               static_cast<uint32_t>(std::max(0.0f, b)));
            if (cov >= 0.99f) row[x] = px565;
            else row[x] = game_assets::blend565(row[x], px565, static_cast<uint8_t>(cov * 255.0f + 0.5f));
        }
    }

    /* 4C. Minimalist Luminous Pearl Jewel Seal at V-Apex (dissolves cleanly as flap lifts) */
    const float seal_a = std::clamp(1.0f - open_ease * 2.5f, 0.0f, 1.0f) * std::min(1.0f, t_sec * 3.5f);
    if (seal_a > 0.02f) {
        const float sx = ecx;
        const float sy = apex_y;
        const float s_rad = 6.6f * scale;
        const float g_rad = 14.5f * scale;
        const int sx0 = std::max(0, static_cast<int>(sx - g_rad) - 1);
        const int sx1 = std::min(kHeroW - 1, static_cast<int>(sx + g_rad) + 1);
        const int sy0 = std::max(0, static_cast<int>(sy - g_rad) - 1);
        const int sy1 = std::min(kHeroH - 1, static_cast<int>(sy + g_rad) + 1);
        for (int y = sy0; y <= sy1; ++y) {
            uint16_t *row = buf + y * kHeroW;
            const float fy = static_cast<float>(y);
            for (int x = sx0; x <= sx1; ++x) {
                const float fx = static_cast<float>(x);
                const float d = std::hypotf(fx - sx, fy - sy);
                if (d >= g_rad) continue;
                if (d <= s_rad + 0.6f) {
                    const float cov = std::clamp(s_rad + 0.5f - d, 0.0f, 1.0f) * seal_a;
                    /* Glossy optical jewel shading: upper-left specular glint + luminous letter core */
                    const float glint_d = std::hypotf(fx - (sx - 2.0f * scale), fy - (sy - 2.0f * scale));
                    const float glint = std::clamp(1.0f - glint_d / (3.2f * scale), 0.0f, 1.0f);
                    const float shade = 0.78f + 0.22f * std::clamp(1.0f - d / s_rad, 0.0f, 1.0f);
                    const float jr = tr * shade + (255.0f - tr * shade) * (glint * 0.85f);
                    const float jg = tg * shade + (255.0f - tg * shade) * (glint * 0.85f);
                    const float jb = tb * shade + (255.0f - tb * shade) * (glint * 0.85f);
                    const uint16_t jc = pack565_rgb(static_cast<uint32_t>(jr),
                                                    static_cast<uint32_t>(jg),
                                                    static_cast<uint32_t>(jb));
                    row[x] = game_assets::blend565(row[x], jc, static_cast<uint8_t>(cov * 255.0f + 0.5f));
                } else {
                    const float u = 1.0f - (d - s_rad) / std::max(1.0f, g_rad - s_rad);
                    const float a = u * u * (0.28f + 0.10f * breathe) * seal_a;
                    row[x] = add_sat565(row[x],
                                        static_cast<uint8_t>(tr * a + 0.5f),
                                        static_cast<uint8_t>(tg * a + 0.5f),
                                        static_cast<uint8_t>(tb * a + 0.5f));
                }
            }
        }
    }
}

void render_strokes_static(uint16_t *buf, int dim, const std::vector<watch_doodle::Stroke> &strokes)
{
    std::fill_n(buf, dim * dim, static_cast<uint16_t>(0x0000));
    int x0 = dim, y0 = dim, x1 = 0, y1 = 0;
    for (const auto &st : strokes) {
        if (st.pts.empty()) continue;
        if (st.pts.size() == 1) {
            const float px = norm_to_px(st.pts[0].x, dim);
            const float py = norm_to_px(st.pts[0].y, dim);
            draw_glow_seg(buf, dim, px, py, px, py, st.color, st.width, x0, y0, x1, y1);
            continue;
        }
        for (size_t i = 1; i < st.pts.size(); ++i) {
            draw_glow_seg(buf, dim,
                          norm_to_px(st.pts[i - 1].x, dim), norm_to_px(st.pts[i - 1].y, dim),
                          norm_to_px(st.pts[i].x, dim), norm_to_px(st.pts[i].y, dim),
                          st.color, st.width, x0, y0, x1, y1);
        }
    }
}

void invalidate_canvas_rect(lv_obj_t *img, int x1, int y1, int x2, int y2)
{
    if (!img || x1 > x2 || y1 > y2) return;
    lv_area_t area{};
    lv_obj_get_coords(img, &area);
    area.x1 += std::max(0, x1);
    area.y1 += std::max(0, y1);
    area.x2 = area.x1 + (std::min(kScr - 1, x2) - std::max(0, x1));
    area.y2 = area.y1 + (std::min(kScr - 1, y2) - std::max(0, y1));
    lv_obj_invalidate_area(img, &area);
}

lv_obj_t *make_round_icon_btn(lv_obj_t *parent, int x, int y, int d, uint32_t bg, uint32_t fg,
                              const char *glyph, lv_event_cb_t cb, void *ud)
{
    lv_obj_t *b = lv_obj_create(parent);
    watch_ui::style_card(b, bg, LV_RADIUS_CIRCLE, 0);
    watch_ui::apply_theme_press(b);
    lv_obj_set_size(b, d, d);
    lv_obj_set_pos(b, x, y);
    if (d < 48) lv_obj_set_ext_click_area(b, (48 - d + 1) / 2);
    lv_obj_add_flag(b, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_remove_flag(b, static_cast<lv_obj_flag_t>(LV_OBJ_FLAG_SCROLLABLE | LV_OBJ_FLAG_EVENT_BUBBLE));
    if (cb) lv_obj_add_event_cb(b, cb, LV_EVENT_SHORT_CLICKED, ud);
    lv_obj_t *l = lv_label_create(b);
    lv_obj_set_style_text_font(l, &font_icons, 0);
    lv_obj_set_style_text_color(l, col(fg), 0);
    lv_label_set_text(l, glyph);
    lv_obj_center(l);
    return b;
}

uint32_t total_points_of(const std::vector<watch_doodle::Stroke> &strokes)
{
    uint32_t n = 0;
    for (const auto &s : strokes) n += static_cast<uint32_t>(s.pts.size());
    return n;
}

uint32_t total_duration_of(const std::vector<watch_doodle::Stroke> &strokes)
{
    uint32_t max_t = 0;
    for (const auto &s : strokes) {
        uint32_t t = s.start_ms;
        // Match the renderer: the first point is at start_ms; each segment lasts at least 4 ms.
        for (size_t i = 1; i < s.pts.size(); ++i) {
            t += std::max<uint32_t>(4, static_cast<uint32_t>(s.pts[i].dt4) * 4u);
        }
        if (t > max_t) max_t = t;
    }
    return max_t;
}

} // namespace

ScreenDoodleMail::ScreenDoodleMail()
    : esp_brookesia::lib_utils::StateBase(BROOKESIA_DESCRIBE_TO_STR(DisplayScreen::DoodleMail))
{
}

ScreenDoodleMail::~ScreenDoodleMail()
{
    cancel_expand();
    stop_replay_timer();
    hide_incoming_overlay();
    clear_body();
    if (toast_timer_) { lv_timer_delete(toast_timer_); toast_timer_ = nullptr; }
    if (screen_) { lv_obj_delete(screen_); screen_ = nullptr; }
}

void ScreenDoodleMail::ensure_ui()
{
    if (screen_) return;
    screen_ = lv_obj_create(nullptr);
    lv_obj_remove_style_all(screen_);
    lv_obj_set_size(screen_, kScr, kScr);
    lv_obj_set_style_bg_color(screen_, col(0x000000), 0);
    lv_obj_set_style_bg_opa(screen_, LV_OPA_COVER, 0);
    lv_obj_remove_flag(screen_, LV_OBJ_FLAG_SCROLLABLE);

    body_ = lv_obj_create(screen_);
    lv_obj_remove_style_all(body_);
    lv_obj_set_size(body_, kScr, kScr);
    lv_obj_set_pos(body_, 0, 0);
    lv_obj_set_style_bg_color(body_, col(0x000000), 0);
    lv_obj_set_style_bg_opa(body_, LV_OPA_COVER, 0);
    lv_obj_remove_flag(body_, LV_OBJ_FLAG_SCROLLABLE);
}

void ScreenDoodleMail::clear_canvas()
{
    if (canvas_img_) {
        lv_image_set_src(canvas_img_, nullptr);
        canvas_img_ = nullptr;
    }
    if (canvas_dsc_.data) {
        lv_image_cache_drop(&canvas_dsc_);
        canvas_dsc_ = {};
    }
    if (canvas_buf_) {
        heap_caps_free(canvas_buf_);
        canvas_buf_ = nullptr;
    }
    tip_has_backup_ = false;
    tip_prev_x_ = -1;
    tip_prev_y_ = -1;
}

lv_obj_t *ScreenDoodleMail::prewarm_root()
{
    ensure_ui();
    // Only the static inbox shell and glyphs. No SD, mailbox, radio or canvas work.
    if (!active_ && lv_obj_get_child_count(body_) == 0) build_inbox_view(true);
    return screen_;
}

void ScreenDoodleMail::clear_body()
{
    clear_canvas();
    // Destroy all rows/images before invalidating their LVGL user data and sources.
    if (body_) lv_obj_clean(body_);
    row_ids_.clear();
    for (auto &t : thumbs_) {
        if (t.dsc.data) lv_image_cache_drop(&t.dsc);
        if (t.buf) heap_caps_free(t.buf);
    }
    thumbs_.clear();
}

void ScreenDoodleMail::stop_replay_timer()
{
    if (replay_timer_) {
        lv_timer_delete(replay_timer_);
        replay_timer_ = nullptr;
    }
    replay_playing_ = false;
}

bool ScreenDoodleMail::can_handle_back_internally() const
{
    if (!active_) return false;
    /* Compose locks edge-swipe so horizontal strokes never accidentally exit! */
    if (view_ == View::Compose) return true;
    if (view_ == View::Replay) return true;
    if (del_modal_) return true;
    return false;
}

bool ScreenDoodleMail::handle_back()
{
    if (!active_) return false;
    if (del_modal_) {
        lv_obj_delete(del_modal_);
        del_modal_ = nullptr;
        return true;
    }
    /* Compose intentionally ignores right-swipe (user exits via top-left Back button). */
    if (view_ == View::Compose) return true;
    if (view_ == View::Replay) {
        if (direct_from_emote_) {
            direct_from_emote_ = false;
            Display::get_instance().trigger_ui_action(BROOKESIA_DESCRIBE_TO_STR(DisplayAction::BackToEmote));
            return true;
        }
        switch_view(View::Inbox);
        return true;
    }
    return false;
}

bool ScreenDoodleMail::has_active_draft() const
{
    return active_ && view_ == View::Compose && !draw_strokes_.empty();
}

void ScreenDoodleMail::set_pending_entry(EntryMode mode, uint64_t replay_id, bool direct_from_emote)
{
    if (has_active_draft()) return;
    pending_mode_ = mode;
    pending_replay_id_ = replay_id;
    direct_from_emote_ = direct_from_emote;
    has_pending_entry_ = true;
}

void ScreenDoodleMail::open_direct(EntryMode mode, uint64_t replay_id)
{
    if (!active_) {
        set_pending_entry(mode, replay_id, true);
        return;
    }
    has_pending_entry_ = false;
    if (has_active_draft()) {
        if (mode != EntryMode::Compose) show_toast("请先完成涂鸦", 0xF59E0B);
        return;
    }
    if (mode == EntryMode::Compose) {
        if (view_ == View::Compose) return;
        draw_strokes_.clear();
        switch_view(View::Compose);
    } else if (mode == EntryMode::Replay && replay_id > 0) {
        if (view_ == View::Replay && replay_id_ == replay_id) return;
        replay_id_ = replay_id;
        switch_view(View::Replay);
    } else {
        if (view_ == View::Inbox) return;
        switch_view(View::Inbox);
    }
}

bool ScreenDoodleMail::on_enter(const std::string &from_state, const std::string &action)
{
    if (from_state == BROOKESIA_DESCRIBE_TO_STR(DisplayScreen::Notifications)) tab_sent_ = false;
    (void)action;
    ensure_ui();
    active_ = true;
    hide_incoming_overlay(false);
    watch_doodle::init();

    lv_screen_load(screen_);
    if (has_pending_entry_) {
        has_pending_entry_ = false;
        const EntryMode m = pending_mode_;
        const uint64_t rid = pending_replay_id_;
        if (m == EntryMode::Replay && rid > 0) {
            replay_id_ = rid;
            switch_view(View::Replay);
        } else if (m == EntryMode::Compose) {
            draw_strokes_.clear();
            switch_view(View::Compose);
        } else {
            switch_view(View::Inbox);
        }
    } else {
        direct_from_emote_ = false;
        switch_view(View::Inbox);
    }

    if (!Display::get_instance().set_active_source_role(Display::DrawSource::Lvgl, [this]() {
            if (!active_ || !screen_) return;
            lv_obj_invalidate(screen_);
            if (auto *r = lv_display_get_refr_timer(lv_obj_get_display(screen_))) lv_timer_ready(r);
        })) {
        return false;
    }
    return true;
}

bool ScreenDoodleMail::on_exit(const std::string &to_state, const std::string &action)
{
    (void)to_state;
    (void)action;
    active_ = false;
    stop_replay_timer();
    clear_body();
    if (del_modal_) { lv_obj_delete(del_modal_); del_modal_ = nullptr; }
    cancel_expand();
    if (toast_timer_) { lv_timer_delete(toast_timer_); toast_timer_ = nullptr; }
    if (toast_pill_) lv_obj_add_flag(toast_pill_, LV_OBJ_FLAG_HIDDEN);
    replay_strokes_.clear();
    draw_strokes_.clear();
    direct_from_emote_ = false;
    return true;
}

void ScreenDoodleMail::show_toast(const char *msg, uint32_t color_hex)
{
    if (!screen_ || !msg) return;
    if (!toast_pill_) {
        toast_pill_ = lv_obj_create(screen_);
        watch_ui::style_card(toast_pill_, 0x1A1E28, LV_RADIUS_CIRCLE, 0);
        lv_obj_set_style_border_width(toast_pill_, 1, 0);
        lv_obj_set_style_border_color(toast_pill_, col(0x383F54), 0);
        lv_obj_set_size(toast_pill_, LV_SIZE_CONTENT, 34);
        lv_obj_set_style_pad_hor(toast_pill_, 16, 0);
        lv_obj_align(toast_pill_, LV_ALIGN_CENTER, 0, 0);
        lv_obj_remove_flag(toast_pill_, static_cast<lv_obj_flag_t>(LV_OBJ_FLAG_CLICKABLE | LV_OBJ_FLAG_SCROLLABLE));
        toast_lbl_ = lv_label_create(toast_pill_);
        lv_obj_set_style_text_font(toast_lbl_, &font_ui_14, 0);
        lv_obj_center(toast_lbl_);
    }
    lv_obj_set_style_text_color(toast_lbl_, col(color_hex), 0);
    lv_label_set_text(toast_lbl_, msg);
    lv_obj_remove_flag(toast_pill_, LV_OBJ_FLAG_HIDDEN);
    lv_obj_move_foreground(toast_pill_);
    if (toast_timer_) lv_timer_delete(toast_timer_);
    toast_timer_ = lv_timer_create([](lv_timer_t *tm) {
        auto *self = static_cast<ScreenDoodleMail *>(lv_timer_get_user_data(tm));
        if (self && self->toast_pill_) lv_obj_add_flag(self->toast_pill_, LV_OBJ_FLAG_HIDDEN);
        if (self) self->toast_timer_ = nullptr;
        lv_timer_delete(tm);
    }, 1500, this);
    if (!toast_timer_) lv_obj_add_flag(toast_pill_, LV_OBJ_FLAG_HIDDEN);
}

void ScreenDoodleMail::cancel_expand()
{
    if (expand_timer_) { lv_timer_delete(expand_timer_); expand_timer_ = nullptr; }
    if (curtain_) { lv_obj_delete(curtain_); curtain_ = nullptr; }
}

void ScreenDoodleMail::start_black_expand(int ox, int oy, uint64_t replay_id)
{
    if (!active_ || view_ != View::Inbox || curtain_) return;
    replay_id_ = replay_id;
    expand_x_ = ox;
    expand_y_ = oy;
    expand_step_ = 0;
    curtain_ = lv_obj_create(screen_);
    if (!curtain_) {
        switch_view(View::Replay);
        return;
    }
    lv_obj_remove_style_all(curtain_);
    lv_obj_set_style_radius(curtain_, LV_RADIUS_CIRCLE, 0);
    lv_obj_set_style_bg_color(curtain_, col(0x000000), 0);
    lv_obj_set_style_bg_opa(curtain_, LV_OPA_COVER, 0);
    lv_obj_set_size(curtain_, 36, 36);
    lv_obj_set_pos(curtain_, ox - 18, oy - 18);
    lv_obj_remove_flag(curtain_, static_cast<lv_obj_flag_t>(LV_OBJ_FLAG_CLICKABLE | LV_OBJ_FLAG_SCROLLABLE));
    lv_obj_move_foreground(curtain_);

    expand_timer_ = lv_timer_create([](lv_timer_t *tm) {
        auto *s = static_cast<ScreenDoodleMail *>(lv_timer_get_user_data(tm));
        if (!s->active_ || s->view_ != View::Inbox || !s->curtain_) {
            s->cancel_expand();
            return;
        }
        constexpr int kSteps = 10;
        const float t = static_cast<float>(++s->expand_step_) / kSteps;
        const float ease = 1.0f - (1.0f - t) * (1.0f - t) * (1.0f - t);
        const int sz = static_cast<int>(36.0f + ease * 500.0f);
        lv_obj_set_size(s->curtain_, sz, sz);
        lv_obj_set_pos(s->curtain_, s->expand_x_ - sz / 2, s->expand_y_ - sz / 2);
        if (s->expand_step_ >= kSteps) s->switch_view(View::Replay);
    }, 20, this);
    if (!expand_timer_) switch_view(View::Replay);
}

void ScreenDoodleMail::switch_view(View v)
{
    // Inbox refresh (including an ACK) may arrive during the opening animation.
    if (v != View::Inbox) cancel_expand();
    stop_replay_timer();
    clear_body();
    if (del_modal_) { lv_obj_delete(del_modal_); del_modal_ = nullptr; }
    replay_hud_back_ = replay_hud_tag_ = replay_hud_btn_replay_ = replay_hud_btn_reply_ = nullptr;
    cmp_back_btn_ = cmp_send_pill_ = cmp_send_lbl_ = cmp_clear_btn_ = nullptr;
    cmp_bar_ = cmp_color_orb_ = cmp_palette_ = cmp_placeholder_ = nullptr;

    view_ = v;
    if (v == View::Inbox) build_inbox_view();
    else if (v == View::Replay) build_replay_view(replay_id_);
    else build_compose_view();
}

void ScreenDoodleMail::refresh_inbox_if_visible()
{
    if (active_ && view_ == View::Inbox) {
        // Refresh only the rows beneath any current delete/retry confirmation.
        clear_body();
        build_inbox_view();
    }
}

/* ==================== VIEW 1: INBOX (MAILBOX APP) ==================== */
void ScreenDoodleMail::build_inbox_view(bool prewarm)
{
    const auto &t = watch_ui::theme();
    const uint32_t unread = prewarm ? 0u : watch_doodle::unread_count();

    /* Top-left safe Back button (69, 40) */
    make_round_icon_btn(body_, 69, 40, 36, t.surface_hi, t.text, WI_BACK, [](lv_event_t *e) {
        auto *self = static_cast<ScreenDoodleMail *>(lv_event_get_user_data(e));
        if (!self) return;
        Display::get_instance().trigger_ui_action(BROOKESIA_DESCRIBE_TO_STR(DisplayAction::ScrollRight));
    }, this);

    /* Top-center safe pill header */
    lv_obj_t *pill = lv_obj_create(body_);
    watch_ui::style_card(pill, unread > 0 ? 0x2B1520 : t.surface, LV_RADIUS_CIRCLE, 0);
    lv_obj_set_size(pill, 136, 32);
    lv_obj_align(pill, LV_ALIGN_TOP_MID, 0, 41);
    lv_obj_remove_flag(pill, static_cast<lv_obj_flag_t>(LV_OBJ_FLAG_CLICKABLE | LV_OBJ_FLAG_SCROLLABLE));
    lv_obj_t *pl = lv_label_create(pill);
    lv_obj_set_style_text_font(pl, &font_ui_14, 0);
    lv_obj_set_style_text_color(pl, col(unread > 0 ? 0xFF8BB6 : t.text), 0);
    char hbuf[40];
    if (unread > 0) std::snprintf(hbuf, sizeof(hbuf), "涂鸦信箱 · %lu未读", static_cast<unsigned long>(unread));
    else std::snprintf(hbuf, sizeof(hbuf), "涂鸦信箱");
    lv_label_set_text(pl, hbuf);
    lv_obj_center(pl);

    /* Primary CTA pill: Compose a letter to Cloud (strictly inside safe chord at y=86) */
    lv_obj_t *cta = lv_obj_create(body_);
    watch_ui::style_card(cta, 0xFF659C, LV_RADIUS_CIRCLE, 0);
    lv_obj_set_style_bg_color(cta, col(0xFF8AB5), LV_STATE_PRESSED);
    lv_obj_set_size(cta, 206, 40);
    lv_obj_align(cta, LV_ALIGN_TOP_MID, 0, 86);
    lv_obj_set_ext_click_area(cta, 4);
    lv_obj_add_flag(cta, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_remove_flag(cta, static_cast<lv_obj_flag_t>(LV_OBJ_FLAG_SCROLLABLE | LV_OBJ_FLAG_EVENT_BUBBLE));
    lv_obj_add_event_cb(cta, [](lv_event_t *e) {
        if (!Display::get_instance().is_click_allowed()) return;
        auto *self = static_cast<ScreenDoodleMail *>(lv_event_get_user_data(e));
        if (!self) return;
        self->draw_strokes_.clear();
        self->switch_view(View::Compose);
    }, LV_EVENT_SHORT_CLICKED, this);
    lv_obj_t *cl = lv_label_create(cta);
    lv_obj_set_style_text_font(cl, &font_ui_14, 0);
    lv_obj_set_style_text_color(cl, col(0x080810), 0);
    lv_label_set_text(cl, "+ 画一封涂鸦");
    lv_obj_center(cl);

    /* Filter tabs: 收件 / 已发 */
    auto make_tab = [&](int x, const char *txt, bool is_sent_tab) {
        const bool sel = (tab_sent_ == is_sent_tab);
        lv_obj_t *tb = lv_obj_create(body_);
        watch_ui::style_card(tb, sel ? 0x2E3140 : t.surface, LV_RADIUS_CIRCLE, 0);
        lv_obj_set_size(tb, 84, 32);
        lv_obj_set_pos(tb, x, 138);
        lv_obj_set_ext_click_area(tb, 8);
        lv_obj_add_flag(tb, LV_OBJ_FLAG_CLICKABLE);
        lv_obj_remove_flag(tb, static_cast<lv_obj_flag_t>(LV_OBJ_FLAG_SCROLLABLE | LV_OBJ_FLAG_EVENT_BUBBLE));
        lv_obj_set_user_data(tb, reinterpret_cast<void *>(is_sent_tab ? 1 : 0));
        lv_obj_add_event_cb(tb, [](lv_event_t *e) {
            auto *self = static_cast<ScreenDoodleMail *>(lv_event_get_user_data(e));
            auto *btn = static_cast<lv_obj_t *>(lv_event_get_current_target(e));
            if (!self || !btn) return;
            const bool want_sent = (lv_obj_get_user_data(btn) != nullptr);
            if (self->tab_sent_ != want_sent) {
                self->tab_sent_ = want_sent;
                self->switch_view(View::Inbox);
            }
        }, LV_EVENT_SHORT_CLICKED, this);
        lv_obj_t *tl = lv_label_create(tb);
        lv_obj_set_style_text_font(tl, &font_ui_14, 0);
        lv_obj_set_style_text_color(tl, col(sel ? 0xFFFFFF : t.text_sub), 0);
        lv_label_set_text(tl, txt);
        lv_obj_center(tl);
    };
    make_tab(86, "收件", false);
    make_tab(190, "已发", true);

    if (prewarm) return;
    const auto letters = watch_doodle::list();
    const int32_t generation = tab_sent_ ? active_mail_generation() : -1;
    // lv_image_set_src keeps the descriptor address. Never grow either vector
    // beyond its reserved capacity while children of this list can reference it.
    thumbs_.reserve(kMaxThumbs);
    row_ids_.reserve(letters.size());

    /* Scrollable letter list */
    lv_obj_t *list = lv_obj_create(body_);
    lv_obj_remove_style_all(list);
    lv_obj_set_size(list, 260, 172);
    lv_obj_align(list, LV_ALIGN_TOP_MID, 0, 178);
    lv_obj_set_flex_flow(list, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_flex_align(list, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    lv_obj_set_style_pad_row(list, 8, 0);
    lv_obj_set_style_pad_bottom(list, 58, 0);
    lv_obj_add_flag(list, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_scroll_dir(list, LV_DIR_VER);
    lv_obj_set_scrollbar_mode(list, LV_SCROLLBAR_MODE_OFF);
    lv_obj_add_event_cb(list, [](lv_event_t *) {
        Display::get_instance().notify_scroll_activity();
    }, LV_EVENT_SCROLL, nullptr);

    int shown = 0;
    for (const auto &m : letters) {
        if (tab_sent_ ? m.from_cloud : !m.from_cloud) continue;
        ++shown;

        lv_obj_t *row = lv_obj_create(list);
        watch_ui::style_card(row, t.surface, 20, 0);
        watch_ui::apply_theme_press(row);
        lv_obj_set_size(row, 236, 58);
        lv_obj_add_flag(row, static_cast<lv_obj_flag_t>(LV_OBJ_FLAG_CLICKABLE | LV_OBJ_FLAG_SCROLL_CHAIN));
        lv_obj_remove_flag(row, LV_OBJ_FLAG_SCROLLABLE);
        row_ids_.push_back(m.id);
        lv_obj_set_user_data(row, &row_ids_.back());

        lv_obj_add_event_cb(row, [](lv_event_t *e) {
            if (!Display::get_instance().is_click_allowed()) return;
            auto *self = static_cast<ScreenDoodleMail *>(lv_event_get_user_data(e));
            auto *card = static_cast<lv_obj_t *>(lv_event_get_current_target(e));
            if (!self || !card) return;
            const auto *id = static_cast<const uint64_t *>(lv_obj_get_user_data(card));
            if (!id) return;
            const uint64_t lid = *id;
            lv_area_t ca{};
            lv_obj_get_coords(card, &ca);
            const int ox = (ca.x1 + ca.x2) / 2;
            const int oy = (ca.y1 + ca.y2) / 2;
            self->start_black_expand(ox, oy, lid);
        }, LV_EVENT_SHORT_CLICKED, this);

        lv_obj_add_event_cb(row, [](lv_event_t *e) {
            auto *self = static_cast<ScreenDoodleMail *>(lv_event_get_user_data(e));
            auto *card = static_cast<lv_obj_t *>(lv_event_get_current_target(e));
            if (!self || !card) return;
            const auto *id = static_cast<const uint64_t *>(lv_obj_get_user_data(card));
            if (!id) return;
            const uint64_t lid = *id;
            self->show_letter_actions(lid);
        }, LV_EVENT_LONG_PRESSED, this);

        /* Left 40x40 vector thumbnail (PSRAM) */
        lv_obj_t *th_wrap = lv_obj_create(row);
        watch_ui::style_card(th_wrap, 0x000000, LV_RADIUS_CIRCLE, 0);
        lv_obj_set_size(th_wrap, kThumb, kThumb);
        lv_obj_set_pos(th_wrap, 9, 9);
        lv_obj_set_style_border_width(th_wrap, 1, 0);
        lv_obj_set_style_border_color(th_wrap, col(0x343846), 0);
        lv_obj_remove_flag(th_wrap, static_cast<lv_obj_flag_t>(LV_OBJ_FLAG_CLICKABLE | LV_OBJ_FLAG_SCROLLABLE));

        bool thumb_ok = false;
        if (static_cast<int>(thumbs_.size()) < kMaxThumbs) {
            std::vector<uint8_t> raw;
            std::vector<watch_doodle::Stroke> sts;
            if (watch_doodle::load_payload_raw(m.id, raw) && watch_doodle::decode_vdl(raw.data(), raw.size(), sts)) {
                auto *px = static_cast<uint16_t *>(
                    heap_caps_malloc(kThumb * kThumb * sizeof(uint16_t), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
                if (px) {
                    render_strokes_static(px, kThumb, sts);
                    ThumbSlot slot{};
                    slot.buf = px;
                    slot.dsc.header.magic = LV_IMAGE_HEADER_MAGIC;
                    slot.dsc.header.cf = LV_COLOR_FORMAT_RGB565;
                    slot.dsc.header.w = kThumb;
                    slot.dsc.header.h = kThumb;
                    slot.dsc.header.stride = kThumb * 2;
                    slot.dsc.data_size = kThumb * kThumb * 2;
                    slot.dsc.data = reinterpret_cast<const uint8_t *>(px);
                    thumbs_.push_back(slot);
                    lv_obj_t *im = lv_image_create(th_wrap);
                    lv_image_set_src(im, &thumbs_.back().dsc);
                    lv_obj_center(im);
                    thumb_ok = true;
                }
            }
        }
        if (!thumb_ok) {
            lv_obj_t *ic = lv_label_create(th_wrap);
            lv_obj_set_style_text_font(ic, &font_icons, 0);
            lv_obj_set_style_text_color(ic, col(0xFF4D8D), 0);
            lv_label_set_text(ic, WI_MAIL_ICON);
            lv_obj_center(ic);
        }

        lv_obj_t *tl = lv_label_create(row);
        lv_obj_set_style_text_font(tl, &font_ui_14, 0);
        lv_obj_set_style_text_color(tl, col(t.text), 0);
        const bool local_only = m.binding_generation < 0 || m.binding_generation != generation;
        const char *status = m.from_cloud ? "来自云端" :
                             m.pending_send ? "待确认" :
                             local_only && (m.send_failed || m.send_uncertain) ? "仅本地" :
                             m.send_uncertain ? "未确认, 长按重试" :
                             m.send_failed ? "失败, 长按重试" : "已发送";
        lv_label_set_text(tl, status);
        lv_obj_set_pos(tl, 58, 10);

        char mbuf[48];
        const unsigned sec10 = std::max<unsigned>(3, (m.duration_ms + 50) / 100);
        std::snprintf(mbuf, sizeof(mbuf), "%u笔 · %u.%us", static_cast<unsigned>(m.stroke_count), sec10 / 10, sec10 % 10);
        lv_obj_t *ml = lv_label_create(row);
        lv_obj_set_style_text_font(ml, &font_ui_14, 0);
        lv_obj_set_style_text_color(ml, col(t.text_sub), 0);
        lv_label_set_text(ml, mbuf);
        lv_obj_set_pos(ml, 58, 32);

        if (m.from_cloud && !m.read) {
            lv_obj_t *dot = lv_obj_create(row);
            watch_ui::style_card(dot, 0xFF4D8D, LV_RADIUS_CIRCLE, 0);
            lv_obj_set_size(dot, 10, 10);
            lv_obj_align(dot, LV_ALIGN_RIGHT_MID, -14, 0);
            lv_obj_remove_flag(dot, static_cast<lv_obj_flag_t>(LV_OBJ_FLAG_CLICKABLE | LV_OBJ_FLAG_SCROLLABLE));
        } else {
            lv_obj_t *ch = lv_label_create(row);
            lv_obj_set_style_text_font(ch, &font_icons, 0);
            lv_obj_set_style_text_color(ch, col(0x5A5F70), 0);
            lv_label_set_text(ch, WI_CHEV_R);
            lv_obj_align(ch, LV_ALIGN_RIGHT_MID, -12, 0);
        }
    }

    if (shown == 0) {
        lv_obj_t *em = lv_label_create(list);
        lv_obj_set_style_text_font(em, &font_ui_14, 0);
        lv_obj_set_style_text_color(em, col(t.text_sub), 0);
        lv_label_set_text(em, tab_sent_ ? "还没有发过涂鸦信" : "暂无来自云端的涂鸦信");
        lv_obj_set_style_pad_top(em, 28, 0);
    }
}

void ScreenDoodleMail::show_letter_actions(uint64_t letter_id)
{
    if (!screen_ || del_modal_) return;
    watch_doodle::LetterMeta meta{};
    if (!watch_doodle::get_meta(letter_id, meta)) {
        show_toast("信箱已更新, 请重试", 0xF59E0B);
        return;
    }
    if (meta.pending_send) {
        show_toast("发送待确认, 稍后再试", 0xF59E0B);
        return;
    }
    modal_letter_id_ = letter_id;
    const bool retry = !meta.from_cloud && (meta.send_failed || meta.send_uncertain) &&
                       meta.binding_generation >= 0 && meta.binding_generation == active_mail_generation();
    del_modal_ = lv_obj_create(screen_);
    lv_obj_remove_style_all(del_modal_);
    lv_obj_set_size(del_modal_, kScr, kScr);
    lv_obj_set_style_bg_color(del_modal_, col(0x000000), 0);
    lv_obj_set_style_bg_opa(del_modal_, LV_OPA_80, 0);
    lv_obj_add_flag(del_modal_, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_remove_flag(del_modal_, LV_OBJ_FLAG_SCROLLABLE);

    lv_obj_t *card = lv_obj_create(del_modal_);
    watch_ui::style_card(card, 0x1E2028, 22, 0);
    lv_obj_set_size(card, 232, 134);
    lv_obj_center(card);
    lv_obj_remove_flag(card, LV_OBJ_FLAG_SCROLLABLE);

    lv_obj_t *lbl = lv_label_create(card);
    lv_obj_set_style_text_font(lbl, &font_ui_20, 0);
    lv_obj_set_style_text_color(lbl, col(0xF2F2F7), 0);
    lv_label_set_text(lbl, retry && meta.send_uncertain ? "重发可能重复" :
                           retry ? "发送失败" : "删除这封涂鸦信?");
    lv_obj_align(lbl, LV_ALIGN_TOP_MID, 0, 22);

    enum class Action : uintptr_t { Cancel, Delete, Retry };
    auto mk = [&](int x, const char *txt, uint32_t bg, uint32_t fg, Action action) {
        lv_obj_t *b = lv_obj_create(card);
        watch_ui::style_card(b, bg, 20, 0);
        watch_ui::apply_theme_press(b);
        lv_obj_set_size(b, retry ? 64 : 94, 48);
        lv_obj_set_pos(b, x, 72);
        lv_obj_add_flag(b, LV_OBJ_FLAG_CLICKABLE);
        lv_obj_remove_flag(b, LV_OBJ_FLAG_SCROLLABLE);
        lv_obj_set_user_data(b, reinterpret_cast<void *>(static_cast<uintptr_t>(action)));
        lv_obj_add_event_cb(b, [](lv_event_t *e) {
            auto *self = static_cast<ScreenDoodleMail *>(lv_event_get_user_data(e));
            auto *btn = static_cast<lv_obj_t *>(lv_event_get_current_target(e));
            if (!self || !btn) return;
            const auto choice = static_cast<Action>(reinterpret_cast<uintptr_t>(lv_obj_get_user_data(btn)));
            const uint64_t lid = self->modal_letter_id_;
            if (self->del_modal_) { lv_obj_delete(self->del_modal_); self->del_modal_ = nullptr; }
            if (choice == Action::Delete) {
                if (watch_doodle::remove(lid)) {
                    watch_cloud::CloudClient::get_instance().send_doodle_delete(lid);
                    Display::get_instance().notify_status_changed_for_snapshots();
                } else {
                    self->show_toast("删除失败, 请重试", 0xFF929C);
                }
                self->switch_view(View::Inbox);
            } else if (choice == Action::Retry) {
                const bool queued = watch_cloud::CloudClient::get_instance().retry_doodle(lid);
                self->switch_view(View::Inbox);
                self->show_toast(queued ? "待确认" : "重试失败", queued ? 0xF59E0B : 0xFF929C);
            }
        }, LV_EVENT_SHORT_CLICKED, this);
        lv_obj_t *l = lv_label_create(b);
        lv_obj_set_style_text_font(l, &font_ui_14, 0);
        lv_obj_set_style_text_color(l, col(fg), 0);
        lv_label_set_text(l, txt);
        lv_obj_center(l);
    };
    mk(retry ? 12 : 16, "取消", 0x2E313D, 0xE2E4EC, Action::Cancel);
    mk(retry ? 84 : 122, "删除", 0xAD1842, 0xFFFFFF, Action::Delete);
    if (retry) mk(156, "重试", 0x2453AF, 0xFFFFFF, Action::Retry);
}

/* ==================== VIEW 2: FULL-BLACK ANIMATED REPLAY ==================== */
void ScreenDoodleMail::set_replay_hud_visible(bool visible)
{
    replay_hud_visible_ = visible;
    auto set_vis = [visible](lv_obj_t *o) {
        if (!o) return;
        if (visible) lv_obj_remove_flag(o, LV_OBJ_FLAG_HIDDEN);
        else lv_obj_add_flag(o, LV_OBJ_FLAG_HIDDEN);
    };
    set_vis(replay_hud_back_);
    set_vis(replay_hud_tag_);
    set_vis(replay_hud_btn_replay_);
    set_vis(replay_hud_btn_reply_);
}

void ScreenDoodleMail::build_replay_view(uint64_t letter_id)
{
    replay_id_ = letter_id;
    watch_doodle::LetterMeta meta{};
    // A send ACK can replace the local ID during the 200 ms opening animation.
    const bool found = watch_doodle::get_meta(letter_id, meta);
    replay_from_cloud_ = meta.from_cloud;

    std::vector<uint8_t> raw;
    replay_strokes_.clear();
    replay_total_ms_ = 1000;
    const bool decoded = found && watch_doodle::load_payload_raw(letter_id, raw) &&
                         watch_doodle::decode_vdl(raw.data(), raw.size(), replay_strokes_, &replay_total_ms_);

    /* Allocate 360x360 PSRAM pure-black canvas (64-byte aligned) */
    const size_t bytes = kScr * kScr * sizeof(uint16_t);
    if (decoded) {
        canvas_buf_ = static_cast<uint16_t *>(heap_caps_aligned_alloc(64, bytes, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
        if (canvas_buf_) canvas_img_ = lv_image_create(body_);
    }
    if (canvas_buf_ && canvas_img_) {
        std::fill_n(canvas_buf_, kScr * kScr, static_cast<uint16_t>(0x0000));
        canvas_dsc_ = {};
        canvas_dsc_.header.magic = LV_IMAGE_HEADER_MAGIC;
        canvas_dsc_.header.cf = LV_COLOR_FORMAT_RGB565;
        canvas_dsc_.header.w = kScr;
        canvas_dsc_.header.h = kScr;
        canvas_dsc_.header.stride = kScr * 2;
        canvas_dsc_.data_size = bytes;
        canvas_dsc_.data = reinterpret_cast<const uint8_t *>(canvas_buf_);

        lv_image_set_src(canvas_img_, &canvas_dsc_);
        lv_obj_set_pos(canvas_img_, 0, 0);
        lv_obj_add_flag(canvas_img_, LV_OBJ_FLAG_CLICKABLE);
        lv_obj_remove_flag(canvas_img_, LV_OBJ_FLAG_SCROLLABLE);

        /* Tap anywhere on the artwork toggles full-screen HUD visibility */
        lv_obj_add_event_cb(canvas_img_, [](lv_event_t *e) {
            auto *self = static_cast<ScreenDoodleMail *>(lv_event_get_user_data(e));
            if (!self) return;
            self->set_replay_hud_visible(!self->replay_hud_visible_);
        }, LV_EVENT_SHORT_CLICKED, this);

        // A failed load, decode or canvas allocation must leave the letter unread.
        if (watch_doodle::mark_read(letter_id)) {
            watch_cloud::CloudClient::get_instance().send_doodle_read(letter_id);
            Display::get_instance().notify_status_changed_for_snapshots();
        }
    } else {
        clear_canvas();
        replay_strokes_.clear();
        replay_id_ = 0;
        direct_from_emote_ = false;
        view_ = View::Inbox;
        build_inbox_view();
        show_toast(found ? "涂鸦打开失败, 请重试" : "信箱已更新, 请重试", 0xF59E0B);
        return;
    }

    /* Top-left safe Back button (69, 40) */
    replay_hud_back_ = make_round_icon_btn(body_, 69, 40, 36, 0x1C1C1E, 0xF5F5F7, WI_BACK, [](lv_event_t *e) {
        auto *self = static_cast<ScreenDoodleMail *>(lv_event_get_user_data(e));
        if (!self) return;
        self->handle_back();
    }, this);

    /* Top-center compact pill */
    replay_hud_tag_ = lv_obj_create(body_);
    watch_ui::style_card(replay_hud_tag_, 0x1C1C1E, LV_RADIUS_CIRCLE, 0);
    lv_obj_set_size(replay_hud_tag_, 112, 30);
    lv_obj_align(replay_hud_tag_, LV_ALIGN_TOP_MID, 0, 42);
    lv_obj_remove_flag(replay_hud_tag_, static_cast<lv_obj_flag_t>(LV_OBJ_FLAG_CLICKABLE | LV_OBJ_FLAG_SCROLLABLE));
    lv_obj_t *tl = lv_label_create(replay_hud_tag_);
    lv_obj_set_style_text_font(tl, &font_ui_14, 0);
    lv_obj_set_style_text_color(tl, col(0xA5A6B5), 0);
    lv_label_set_text(tl, replay_from_cloud_ ? "来自云端" : "发往云端");
    lv_obj_center(tl);

    /* Bottom TWO icon-only circular buttons (48x48, watchOS dark titanium + porcelain white) */
    replay_hud_btn_replay_ = make_round_icon_btn(body_, 121, 280, 48, 0x1C1C1E, 0xF5F5F7, WI_REFRESH, [](lv_event_t *e) {
        auto *self = static_cast<ScreenDoodleMail *>(lv_event_get_user_data(e));
        if (self) self->start_replay_playback();
    }, this);

    replay_hud_btn_reply_ = make_round_icon_btn(body_, 191, 280, 48, 0xF5F5F7, 0x0B0B0D, WI_PEN, [](lv_event_t *e) {
        auto *self = static_cast<ScreenDoodleMail *>(lv_event_get_user_data(e));
        if (!self) return;
        self->draw_strokes_.clear();
        self->switch_view(View::Compose);
    }, this);

    start_replay_playback();
}

void ScreenDoodleMail::start_replay_playback()
{
    stop_replay_timer();
    set_replay_hud_visible(false);
    tip_has_backup_ = false;
    tip_prev_x_ = -1;
    tip_prev_y_ = -1;

    if (canvas_buf_ && canvas_img_) {
        std::fill_n(canvas_buf_, kScr * kScr, static_cast<uint16_t>(0x0000));
        lv_obj_invalidate(canvas_img_);
    }
    if (replay_strokes_.empty()) {
        set_replay_hud_visible(true);
        return;
    }

    replay_start_us_ = esp_timer_get_time() + 100000LL; /* 100 ms dramatic black pause */
    replay_last_ms_ = 0;
    replay_timeline_ms_ = total_duration_of(replay_strokes_);
    replay_playing_ = true;
    replay_timer_ = lv_timer_create([](lv_timer_t *tm) {
        auto *self = static_cast<ScreenDoodleMail *>(lv_timer_get_user_data(tm));
        if (self) self->step_replay_frame();
    }, 25, this);
    if (!replay_timer_) {
        replay_playing_ = false;
        render_strokes_static(canvas_buf_, kScr, replay_strokes_);
        lv_obj_invalidate(canvas_img_);
        set_replay_hud_visible(true);
    }
}

void ScreenDoodleMail::step_replay_frame()
{
    if (!replay_playing_ || !canvas_buf_ || !canvas_img_) return;
    const int64_t now_us = esp_timer_get_time();
    if (now_us < replay_start_us_) return;

    const uint32_t total_ms = std::max<uint32_t>(300, replay_total_ms_);
    const uint32_t elapsed_ms = static_cast<uint32_t>(std::min<int64_t>((now_us - replay_start_us_) / 1000LL, total_ms));
    // VDL1 can cap its duration at 18 s without shortening the encoded segments.
    // Advance in source time so even a late final frame reaches the last point.
    const uint32_t cur_ms = replay_timeline_ms_ > total_ms
        ? static_cast<uint32_t>(uint64_t{elapsed_ms} * replay_timeline_ms_ / total_ms) : elapsed_ms;
    const uint32_t prev_ms = replay_last_ms_;

    int min_x = kScr, min_y = kScr, max_x = -1, max_y = -1;

    /* 1. Restore previous luminous pen tip patch cleanly */
    if (tip_has_backup_ && tip_prev_x_ >= 0 && tip_prev_y_ >= 0) {
        for (int dy = -8; dy <= 8; ++dy) {
            const int py = tip_prev_y_ + dy;
            if (py < 0 || py >= kScr) continue;
            for (int dx = -8; dx <= 8; ++dx) {
                const int px = tip_prev_x_ + dx;
                if (px < 0 || px >= kScr) continue;
                canvas_buf_[py * kScr + px] = tip_backup_[(dy + 8) * 17 + (dx + 8)];
            }
        }
        min_x = std::min(min_x, std::max(0, tip_prev_x_ - 8));
        min_y = std::min(min_y, std::max(0, tip_prev_y_ - 8));
        max_x = std::max(max_x, std::min(kScr - 1, tip_prev_x_ + 8));
        max_y = std::max(max_y, std::min(kScr - 1, tip_prev_y_ + 8));
        tip_has_backup_ = false;
    }

    /* 2. Draw all newly elapsed stroke segments in [prev_ms, cur_ms] */
    bool has_tip = false;
    float tip_x = 0.0f, tip_y = 0.0f;
    uint8_t tip_color = 0;

    for (const auto &st : replay_strokes_) {
        if (st.pts.empty() || cur_ms < st.start_ms) continue;
        if (st.pts.size() == 1) {
            if (prev_ms <= st.start_ms && cur_ms >= st.start_ms) {
                const float x = norm_to_px(st.pts[0].x, kScr);
                const float y = norm_to_px(st.pts[0].y, kScr);
                draw_glow_seg(canvas_buf_, kScr, x, y, x, y, st.color, st.width, min_x, min_y, max_x, max_y);
                has_tip = true; tip_x = x; tip_y = y; tip_color = st.color;
            }
            continue;
        }
        uint32_t seg_t0 = st.start_ms;
        for (size_t i = 1; i < st.pts.size(); ++i) {
            const uint32_t dt = std::max<uint32_t>(4, static_cast<uint32_t>(st.pts[i].dt4) * 4u);
            const uint32_t seg_t1 = seg_t0 + dt;
            if (seg_t1 > prev_ms && seg_t0 <= cur_ms) {
                const float x0 = norm_to_px(st.pts[i - 1].x, kScr);
                const float y0 = norm_to_px(st.pts[i - 1].y, kScr);
                const float x1 = norm_to_px(st.pts[i].x, kScr);
                const float y1 = norm_to_px(st.pts[i].y, kScr);

                const float f0 = (prev_ms <= seg_t0) ? 0.0f
                    : std::min(1.0f, static_cast<float>(prev_ms - seg_t0) / static_cast<float>(dt));
                const float f1 = (cur_ms >= seg_t1) ? 1.0f
                    : std::min(1.0f, static_cast<float>(cur_ms - seg_t0) / static_cast<float>(dt));
                if (f1 > f0 || (i == 1 && prev_ms == 0)) {
                    const float ax = x0 + (x1 - x0) * f0;
                    const float ay = y0 + (y1 - y0) * f0;
                    const float bx = x0 + (x1 - x0) * f1;
                    const float by = y0 + (y1 - y0) * f1;
                    draw_glow_seg(canvas_buf_, kScr, ax, ay, bx, by, st.color, st.width, min_x, min_y, max_x, max_y);
                    has_tip = true; tip_x = bx; tip_y = by; tip_color = st.color;
                }
            }
            seg_t0 = seg_t1;
            if (seg_t0 > cur_ms) break;
        }
    }

    replay_last_ms_ = cur_ms;
    const bool done = (elapsed_ms >= total_ms);

    /* 3. Draw luminous pen tip spark while actively playing */
    if (has_tip && !done) {
        tip_prev_x_ = std::clamp(static_cast<int>(tip_x + 0.5f), 0, kScr - 1);
        tip_prev_y_ = std::clamp(static_cast<int>(tip_y + 0.5f), 0, kScr - 1);
        for (int dy = -8; dy <= 8; ++dy) {
            const int py = tip_prev_y_ + dy;
            for (int dx = -8; dx <= 8; ++dx) {
                const int px = tip_prev_x_ + dx;
                tip_backup_[(dy + 8) * 17 + (dx + 8)] =
                    (px >= 0 && px < kScr && py >= 0 && py < kScr) ? canvas_buf_[py * kScr + px] : 0;
            }
        }
        tip_has_backup_ = true;
        draw_pen_tip_spark(canvas_buf_, tip_x, tip_y, watch_doodle::kPaletteHex[tip_color & 7u]);
        min_x = std::min(min_x, std::max(0, tip_prev_x_ - 8));
        min_y = std::min(min_y, std::max(0, tip_prev_y_ - 8));
        max_x = std::max(max_x, std::min(kScr - 1, tip_prev_x_ + 8));
        max_y = std::max(max_y, std::min(kScr - 1, tip_prev_y_ + 8));
    }

    if (min_x <= max_x && min_y <= max_y) {
        invalidate_canvas_rect(canvas_img_, min_x, min_y, max_x, max_y);
    }

    if (done) {
        stop_replay_timer();
        set_replay_hud_visible(true);
    }
}

/* ==================== VIEW 3: WATCH COMPOSE (DRAW & SEND TO CLOUD) ==================== */
void ScreenDoodleMail::compose_redraw_all()
{
    if (!canvas_buf_ || !canvas_img_) return;
    render_strokes_static(canvas_buf_, kScr, draw_strokes_);
    lv_obj_invalidate(canvas_img_);
}

void ScreenDoodleMail::compose_update_chrome()
{
    const bool has_ink = !draw_strokes_.empty();
    const bool hide_all = drawing_now_;
    auto vis = [hide_all](lv_obj_t *o, bool extra_show = true) {
        if (!o) return;
        if (hide_all || !extra_show) lv_obj_add_flag(o, LV_OBJ_FLAG_HIDDEN);
        else lv_obj_remove_flag(o, LV_OBJ_FLAG_HIDDEN);
    };
    vis(cmp_back_btn_);
    vis(cmp_send_pill_);
    vis(cmp_clear_btn_);
    vis(cmp_bar_);
    vis(cmp_placeholder_, !has_ink);
    if (hide_all && cmp_palette_) {
        palette_open_ = false;
        lv_obj_add_flag(cmp_palette_, LV_OBJ_FLAG_HIDDEN);
    }
    if (cmp_send_pill_ && cmp_send_lbl_) {
        lv_obj_set_style_bg_color(cmp_send_pill_, col(has_ink ? 0xFF659C : 0x1C1C21), 0);
        lv_obj_set_style_bg_color(cmp_send_pill_, col(has_ink ? 0xFF8AB5 : 0x242831), LV_STATE_PRESSED);
        lv_obj_set_style_text_color(cmp_send_lbl_, col(has_ink ? 0x080810 : 0xB5B6C6), 0);
        lv_label_set_text(cmp_send_lbl_, has_ink ? "发送云端" : "手指涂鸦");
    }
    if (cmp_color_orb_) {
        lv_obj_set_style_bg_color(cmp_color_orb_, col(watch_doodle::kPaletteHex[draw_color_ & 7u]), 0);
    }
}

void ScreenDoodleMail::compose_toggle_palette(bool open)
{
    palette_open_ = open;
    if (!cmp_palette_) return;
    if (open) lv_obj_remove_flag(cmp_palette_, LV_OBJ_FLAG_HIDDEN);
    else lv_obj_add_flag(cmp_palette_, LV_OBJ_FLAG_HIDDEN);
}

void ScreenDoodleMail::compose_send_now()
{
    if (draw_strokes_.empty()) {
        show_toast("请先画一笔再发送", 0xF59E0B);
        return;
    }
    const auto snap = watch_cloud::CloudClient::get_instance().snapshot();
    if (!snap.bound || snap.unbind_pending || snap.binding_generation < 0) {
        show_toast("请先在设置绑定云端", 0xF59E0B);
        return;
    }
    if (!snap.connected) {
        show_toast("云端未连接, 稍后再试", 0xF59E0B);
        return;
    }

    std::vector<uint8_t> raw;
    std::string b64;
    uint16_t dur_ms = 0;
    uint8_t sc = 0;
    if (!watch_doodle::encode_vdl_raw(draw_strokes_, raw, dur_ms, sc) ||
        !watch_doodle::encode_vdl_b64(draw_strokes_, b64, dur_ms, sc)) {
        show_toast("涂鸦编码失败", 0xFF929C);
        return;
    }

    const uint64_t lid = watch_doodle::add_outgoing(raw, dur_ms, sc, snap.binding_generation);
    if (lid == 0) {
        show_toast("发送失败, 请重试", 0xFF929C);
        return;
    }

    const bool queued = watch_cloud::CloudClient::get_instance().send_doodle_b64(lid, b64);
    if (queued) status_led::pulse(350);
    draw_strokes_.clear();
    tab_sent_ = true;
    switch_view(View::Inbox);
    show_toast(queued ? "待确认" : "发送失败, 长按重试", queued ? 0xF59E0B : 0xFF929C);
}

void ScreenDoodleMail::build_compose_view()
{
    drawing_now_ = false;
    palette_open_ = false;
    draw_last_end_us_ = 0;

    const size_t bytes = kScr * kScr * sizeof(uint16_t);
    canvas_buf_ = static_cast<uint16_t *>(heap_caps_aligned_alloc(64, bytes, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
    if (canvas_buf_) {
        std::fill_n(canvas_buf_, kScr * kScr, static_cast<uint16_t>(0x0000));
        canvas_dsc_ = {};
        canvas_dsc_.header.magic = LV_IMAGE_HEADER_MAGIC;
        canvas_dsc_.header.cf = LV_COLOR_FORMAT_RGB565;
        canvas_dsc_.header.w = kScr;
        canvas_dsc_.header.h = kScr;
        canvas_dsc_.header.stride = kScr * 2;
        canvas_dsc_.data_size = bytes;
        canvas_dsc_.data = reinterpret_cast<const uint8_t *>(canvas_buf_);

        canvas_img_ = lv_image_create(body_);
        lv_image_set_src(canvas_img_, &canvas_dsc_);
        lv_obj_set_pos(canvas_img_, 0, 0);
        lv_obj_add_flag(canvas_img_, LV_OBJ_FLAG_CLICKABLE);
        lv_obj_remove_flag(canvas_img_, LV_OBJ_FLAG_SCROLLABLE);

        lv_obj_add_event_cb(canvas_img_, [](lv_event_t *e) {
            const lv_event_code_t code = lv_event_get_code(e);
            if (code != LV_EVENT_PRESSED && code != LV_EVENT_PRESSING &&
                code != LV_EVENT_RELEASED && code != LV_EVENT_PRESS_LOST) {
                return;
            }
            auto *self = static_cast<ScreenDoodleMail *>(lv_event_get_user_data(e));
            if (!self || !self->canvas_buf_) return;

            if (code == LV_EVENT_RELEASED || code == LV_EVENT_PRESS_LOST) {
                if (self->drawing_now_) {
                    self->drawing_now_ = false;
                    self->draw_last_end_us_ = esp_timer_get_time();
                    self->compose_update_chrome();
                }
                return;
            }

            lv_indev_t *indev = lv_event_get_indev(e);
            if (!indev) return;
            lv_point_t pt{};
            lv_indev_get_point(indev, &pt);
            const int x = std::clamp<int>(pt.x, 0, kScr - 1);
            const int y = std::clamp<int>(pt.y, 0, kScr - 1);
            const int dx_c = x - 180;
            const int dy_c = y - 180;
            if (dx_c * dx_c + dy_c * dy_c > 176 * 176) return;

            const int64_t now_us = esp_timer_get_time();
            if (code == LV_EVENT_PRESSED) {
                if (self->palette_open_) {
                    self->compose_toggle_palette(false);
                    return;
                }
                if (self->draw_strokes_.size() >= watch_doodle::kMaxStrokes ||
                    total_points_of(self->draw_strokes_) >= watch_doodle::kMaxPoints) {
                    self->show_toast("笔画已达上限", 0xF59E0B);
                    return;
                }
                uint16_t start_ms = 0;
                if (!self->draw_strokes_.empty()) {
                    const uint32_t prev_end = total_duration_of(self->draw_strokes_);
                    const uint32_t gap = (self->draw_last_end_us_ > 0)
                        ? static_cast<uint32_t>(std::clamp<int64_t>((now_us - self->draw_last_end_us_) / 1000LL, 80, 420))
                        : 180u;
                    start_ms = static_cast<uint16_t>(std::min<uint32_t>(17500, prev_end + gap));
                }
                watch_doodle::Stroke st{};
                st.color = self->draw_color_;
                st.width = self->draw_width_;
                st.start_ms = start_ms;
                st.pts.push_back(watch_doodle::Point{px_to_norm(x), px_to_norm(y), 0});
                self->draw_strokes_.push_back(std::move(st));
                self->drawing_now_ = true;
                self->draw_last_pt_us_ = now_us;
                self->draw_last_x_ = x;
                self->draw_last_y_ = y;
                self->compose_update_chrome();

                int x0 = kScr, y0 = kScr, x1 = -1, y1 = -1;
                draw_glow_seg(self->canvas_buf_, kScr, static_cast<float>(x), static_cast<float>(y),
                              static_cast<float>(x), static_cast<float>(y),
                              self->draw_color_, self->draw_width_, x0, y0, x1, y1);
                invalidate_canvas_rect(self->canvas_img_, x0, y0, x1, y1);
            } else if (code == LV_EVENT_PRESSING && self->drawing_now_ && !self->draw_strokes_.empty()) {
                if (self->draw_strokes_.back().pts.size() >= watch_doodle::kMaxStrokePoints ||
                    total_points_of(self->draw_strokes_) >= watch_doodle::kMaxPoints) {
                    self->drawing_now_ = false;
                    self->draw_last_end_us_ = now_us;
                    self->compose_update_chrome();
                    self->show_toast("笔画已达上限", 0xF59E0B);
                    return;
                }
                const int ddx = x - self->draw_last_x_;
                const int ddy = y - self->draw_last_y_;
                const int dt_ms = static_cast<int>((now_us - self->draw_last_pt_us_) / 1000LL);
                if (ddx * ddx + ddy * ddy < 10 && dt_ms < 26) return;
                const uint8_t dt4 = static_cast<uint8_t>(std::clamp((dt_ms + 2) / 4, 2, 255));
                self->draw_strokes_.back().pts.push_back(watch_doodle::Point{px_to_norm(x), px_to_norm(y), dt4});

                int x0 = kScr, y0 = kScr, x1 = -1, y1 = -1;
                draw_glow_seg(self->canvas_buf_, kScr,
                              static_cast<float>(self->draw_last_x_), static_cast<float>(self->draw_last_y_),
                              static_cast<float>(x), static_cast<float>(y),
                              self->draw_color_, self->draw_width_, x0, y0, x1, y1);
                invalidate_canvas_rect(self->canvas_img_, x0, y0, x1, y1);
                self->draw_last_pt_us_ = now_us;
                self->draw_last_x_ = x;
                self->draw_last_y_ = y;
            }
        }, LV_EVENT_ALL, this);
    }

    /* Subtle placeholder hint in center */
    cmp_placeholder_ = lv_label_create(body_);
    lv_obj_set_style_text_font(cmp_placeholder_, &font_ui_14, 0);
    lv_obj_set_style_text_color(cmp_placeholder_, col(0xA5A6B5), 0);
    lv_label_set_text(cmp_placeholder_, "在黑屏上直接画画");
    lv_obj_center(cmp_placeholder_);
    lv_obj_remove_flag(cmp_placeholder_, LV_OBJ_FLAG_CLICKABLE);

    /* Top-left safe Back (69, 40) */
    cmp_back_btn_ = make_round_icon_btn(body_, 69, 40, 36, 0x23252F, 0xF2F2F7, WI_BACK, [](lv_event_t *e) {
        auto *self = static_cast<ScreenDoodleMail *>(lv_event_get_user_data(e));
        if (!self) return;
        self->draw_strokes_.clear();
        if (self->direct_from_emote_) {
            self->direct_from_emote_ = false;
            Display::get_instance().trigger_ui_action(BROOKESIA_DESCRIBE_TO_STR(DisplayAction::BackToEmote));
        } else {
            self->switch_view(View::Inbox);
        }
    }, this);

    /* Top-center safe Send pill (y=41, w=120, h=32) */
    cmp_send_pill_ = lv_obj_create(body_);
    watch_ui::style_card(cmp_send_pill_, 0x1C1C21, LV_RADIUS_CIRCLE, 0);
    lv_obj_set_size(cmp_send_pill_, 120, 32);
    lv_obj_align(cmp_send_pill_, LV_ALIGN_TOP_MID, 0, 41);
    lv_obj_set_ext_click_area(cmp_send_pill_, 8);
    lv_obj_add_flag(cmp_send_pill_, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_remove_flag(cmp_send_pill_, static_cast<lv_obj_flag_t>(LV_OBJ_FLAG_SCROLLABLE | LV_OBJ_FLAG_EVENT_BUBBLE));
    lv_obj_add_event_cb(cmp_send_pill_, [](lv_event_t *e) {
        auto *self = static_cast<ScreenDoodleMail *>(lv_event_get_user_data(e));
        if (self) self->compose_send_now();
    }, LV_EVENT_SHORT_CLICKED, this);
    cmp_send_lbl_ = lv_label_create(cmp_send_pill_);
    lv_obj_set_style_text_font(cmp_send_lbl_, &font_ui_14, 0);
    lv_obj_center(cmp_send_lbl_);

    /* Top-right safe Clear button (255, 40) */
    cmp_clear_btn_ = make_round_icon_btn(body_, 255, 40, 36, 0x23252F, 0xE2E4EC, WI_DELETE, [](lv_event_t *e) {
        auto *self = static_cast<ScreenDoodleMail *>(lv_event_get_user_data(e));
        if (!self) return;
        self->draw_strokes_.clear();
        self->compose_redraw_all();
        self->compose_update_chrome();
    }, this);

    /* Bottom compact tool capsule (strictly inside R_safe=172: y=280..330, w=156) */
    cmp_bar_ = lv_obj_create(body_);
    watch_ui::style_card(cmp_bar_, 0x1C1C21, LV_RADIUS_CIRCLE, 0);
    lv_obj_set_size(cmp_bar_, 156, 50);
    lv_obj_set_pos(cmp_bar_, 102, 280);
    lv_obj_remove_flag(cmp_bar_, static_cast<lv_obj_flag_t>(LV_OBJ_FLAG_SCROLLABLE | LV_OBJ_FLAG_EVENT_BUBBLE));

    /* Undo icon button inside bar */
    make_round_icon_btn(cmp_bar_, 6, 6, 38, 0x2B2D36, 0xF2F2F7, WI_BACKSP, [](lv_event_t *e) {
        auto *self = static_cast<ScreenDoodleMail *>(lv_event_get_user_data(e));
        if (!self || self->draw_strokes_.empty()) return;
        self->draw_strokes_.pop_back();
        self->compose_redraw_all();
        self->compose_update_chrome();
    }, this);

    /* Active color orb inside bar (tap opens/closes palette) */
    cmp_color_orb_ = lv_obj_create(cmp_bar_);
    watch_ui::style_card(cmp_color_orb_, watch_doodle::kPaletteHex[draw_color_ & 7u], LV_RADIUS_CIRCLE, 0);
    lv_obj_set_size(cmp_color_orb_, 38, 38);
    lv_obj_set_pos(cmp_color_orb_, 59, 6);
    lv_obj_set_ext_click_area(cmp_color_orb_, 5);
    lv_obj_set_style_border_width(cmp_color_orb_, 2, 0);
    lv_obj_set_style_border_color(cmp_color_orb_, col(0xFFFFFF), 0);
    lv_obj_add_flag(cmp_color_orb_, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_remove_flag(cmp_color_orb_, static_cast<lv_obj_flag_t>(LV_OBJ_FLAG_SCROLLABLE | LV_OBJ_FLAG_EVENT_BUBBLE));
    lv_obj_add_event_cb(cmp_color_orb_, [](lv_event_t *e) {
        auto *self = static_cast<ScreenDoodleMail *>(lv_event_get_user_data(e));
        if (self) self->compose_toggle_palette(!self->palette_open_);
    }, LV_EVENT_SHORT_CLICKED, this);

    /* Brush width quick-cycle button inside bar */
    lv_obj_t *sz_btn = lv_obj_create(cmp_bar_);
    watch_ui::style_card(sz_btn, 0x2B2D36, LV_RADIUS_CIRCLE, 0);
    watch_ui::apply_theme_press(sz_btn);
    lv_obj_set_size(sz_btn, 38, 38);
    lv_obj_set_pos(sz_btn, 112, 6);
    lv_obj_set_ext_click_area(sz_btn, 5);
    lv_obj_add_flag(sz_btn, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_remove_flag(sz_btn, static_cast<lv_obj_flag_t>(LV_OBJ_FLAG_SCROLLABLE | LV_OBJ_FLAG_EVENT_BUBBLE));
    lv_obj_t *sz_dot = lv_obj_create(sz_btn);
    watch_ui::style_card(sz_dot, 0xF2F2F7, LV_RADIUS_CIRCLE, 0);
    const int init_d = 6 + draw_width_ * 4;
    lv_obj_set_size(sz_dot, init_d, init_d);
    lv_obj_center(sz_dot);
    lv_obj_remove_flag(sz_dot, static_cast<lv_obj_flag_t>(LV_OBJ_FLAG_CLICKABLE | LV_OBJ_FLAG_SCROLLABLE));
    lv_obj_set_user_data(sz_btn, sz_dot);
    lv_obj_add_event_cb(sz_btn, [](lv_event_t *e) {
        auto *self = static_cast<ScreenDoodleMail *>(lv_event_get_user_data(e));
        auto *btn = static_cast<lv_obj_t *>(lv_event_get_current_target(e));
        if (!self || !btn) return;
        self->draw_width_ = static_cast<uint8_t>((self->draw_width_ + 1) % 3);
        auto *dot = static_cast<lv_obj_t *>(lv_obj_get_user_data(btn));
        const int dd = 6 + self->draw_width_ * 4;
        if (dot) { lv_obj_set_size(dot, dd, dd); lv_obj_center(dot); }
    }, LV_EVENT_SHORT_CLICKED, this);

    /* Floating 8-color palette popup (strictly inside central chord y=166..274) */
    cmp_palette_ = lv_obj_create(body_);
    watch_ui::style_card(cmp_palette_, 0x1E2029, 20, 0);
    lv_obj_set_style_border_width(cmp_palette_, 1, 0);
    lv_obj_set_style_border_color(cmp_palette_, col(0x363A4B), 0);
    lv_obj_set_size(cmp_palette_, 226, 108);
    lv_obj_set_pos(cmp_palette_, 67, 166);
    lv_obj_add_flag(cmp_palette_, LV_OBJ_FLAG_HIDDEN);
    lv_obj_remove_flag(cmp_palette_, static_cast<lv_obj_flag_t>(LV_OBJ_FLAG_SCROLLABLE | LV_OBJ_FLAG_EVENT_BUBBLE));

    for (uint8_t i = 0; i < 8; ++i) {
        const int col_i = i % 4;
        const int row_i = i / 4;
        lv_obj_t *sw = lv_obj_create(cmp_palette_);
        watch_ui::style_card(sw, watch_doodle::kPaletteHex[i], LV_RADIUS_CIRCLE, 0);
        lv_obj_set_size(sw, 28, 28);
        lv_obj_set_pos(sw, 20 + col_i * 52, 13 + row_i * 52);
        lv_obj_set_ext_click_area(sw, 10);
        lv_obj_add_flag(sw, LV_OBJ_FLAG_CLICKABLE);
        lv_obj_remove_flag(sw, static_cast<lv_obj_flag_t>(LV_OBJ_FLAG_SCROLLABLE | LV_OBJ_FLAG_EVENT_BUBBLE));
        lv_obj_set_user_data(sw, reinterpret_cast<void *>(static_cast<uintptr_t>(i)));
        lv_obj_add_event_cb(sw, [](lv_event_t *e) {
            auto *self = static_cast<ScreenDoodleMail *>(lv_event_get_user_data(e));
            auto *btn = static_cast<lv_obj_t *>(lv_event_get_current_target(e));
            if (!self || !btn) return;
            self->draw_color_ = static_cast<uint8_t>(reinterpret_cast<uintptr_t>(lv_obj_get_user_data(btn)));
            self->compose_toggle_palette(false);
            self->compose_update_chrome();
        }, LV_EVENT_SHORT_CLICKED, this);
    }

    compose_update_chrome();
}

/* ==================== TOP-LAYER INCOMING ENVELOPE ARRIVAL MODAL ==================== */
void ScreenDoodleMail::hide_incoming_overlay(bool restore_emote)
{
    if (inc_anim_timer_) {
        lv_timer_delete(inc_anim_timer_);
        inc_anim_timer_ = nullptr;
    }
    if (inc_hero_img_) {
        lv_image_set_src(inc_hero_img_, nullptr);
        inc_hero_img_ = nullptr;
    }
    if (inc_hero_dsc_.data) {
        lv_image_cache_drop(&inc_hero_dsc_);
        inc_hero_dsc_ = {};
    }
    if (inc_hero_buf_) {
        heap_caps_free(inc_hero_buf_);
        inc_hero_buf_ = nullptr;
    }
    inc_top_row_ = inc_title_lbl_ = inc_meta_lbl_ = inc_btn_later_ = inc_btn_open_ = inc_iris_ = nullptr;
    inc_opening_ = false;
    if (inc_overlay_) {
        inc_hidden_us_ = esp_timer_get_time();
        lv_obj_delete(inc_overlay_);
        inc_overlay_ = nullptr;
        if (inc_was_emote_) {
            inc_was_emote_ = false;
            if (restore_emote) {
                Display::get_instance().force_lvgl_overlay(false);
            }
        }
    }
}

static bool other_top_modal(lv_obj_t *top, lv_obj_t *ignore = nullptr)
{
    if (!top) return true;
    // OTA, binding and boot dialogs are also full-screen children of the top layer.
    for (uint32_t i = 0; i < lv_obj_get_child_count(top); ++i) {
        auto *o = lv_obj_get_child(top, i);
        if (o != ignore && !lv_obj_has_flag(o, LV_OBJ_FLAG_HIDDEN) && lv_obj_has_flag(o, LV_OBJ_FLAG_CLICKABLE) &&
            lv_obj_get_style_width(o, LV_PART_MAIN) == kScr && lv_obj_get_style_height(o, LV_PART_MAIN) == kScr) return true;
    }
    return false;
}

void ScreenDoodleMail::show_incoming_overlay(uint64_t letter_id)
{
    if (has_active_draft() || inc_overlay_ || del_modal_ || curtain_) return;
    lv_obj_t *top = lv_layer_top();
    if (other_top_modal(top)) return;

    const bool on_emote = (Display::get_instance().current_screen_name() ==
                           BROOKESIA_DESCRIBE_TO_STR(DisplayScreen::Emote));
    inc_was_emote_ = on_emote;
    if (on_emote) Display::get_instance().force_lvgl_overlay(true);

    inc_letter_id_ = letter_id;
    inc_opening_ = false;
    inc_show_us_ = esp_timer_get_time();
    inc_open_us_ = 0;
    status_led::pulse(650);

    watch_doodle::LetterMeta meta{};
    watch_doodle::get_meta(letter_id, meta);

    /* Extract dominant ink hue from the incoming letter for subtle adaptive OLED reflection */
    inc_accent_hex_ = 0x7DD3FC; /* Refined watchOS ice-platinum default */
    {
        std::vector<uint8_t> raw;
        std::vector<watch_doodle::Stroke> sts;
        if (watch_doodle::load_payload_raw(letter_id, raw) &&
            watch_doodle::decode_vdl(raw.data(), raw.size(), sts) && !sts.empty()) {
            inc_accent_hex_ = watch_doodle::kPaletteHex[sts[0].color & 7u];
        }
    }

    inc_overlay_ = lv_obj_create(top);
    if (!inc_overlay_) {
        if (on_emote) Display::get_instance().force_lvgl_overlay(false);
        inc_was_emote_ = false;
        return;
    }
    lv_obj_remove_style_all(inc_overlay_);
    lv_obj_set_size(inc_overlay_, kScr, kScr);
    lv_obj_set_pos(inc_overlay_, 0, 0);
    lv_obj_set_style_bg_color(inc_overlay_, col(0x000000), 0);
    lv_obj_set_style_bg_opa(inc_overlay_, LV_OPA_COVER, 0);
    lv_obj_add_flag(inc_overlay_, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_remove_flag(inc_overlay_, LV_OBJ_FLAG_SCROLLABLE);

    /* Whisper-quiet watchOS top caption: subtle adaptive dot + "来自云端" (no bulky colored pill) */
    inc_top_row_ = lv_obj_create(inc_overlay_);
    lv_obj_remove_style_all(inc_top_row_);
    lv_obj_set_size(inc_top_row_, LV_SIZE_CONTENT, 20);
    lv_obj_set_flex_flow(inc_top_row_, LV_FLEX_FLOW_ROW);
    lv_obj_set_flex_align(inc_top_row_, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    lv_obj_set_style_pad_column(inc_top_row_, 6, 0);
    lv_obj_align(inc_top_row_, LV_ALIGN_TOP_MID, 0, 22);
    lv_obj_set_style_opa(inc_top_row_, 0, 0);
    lv_obj_remove_flag(inc_top_row_, static_cast<lv_obj_flag_t>(LV_OBJ_FLAG_CLICKABLE | LV_OBJ_FLAG_SCROLLABLE));

    lv_obj_t *tdot = lv_obj_create(inc_top_row_);
    lv_obj_remove_style_all(tdot);
    lv_obj_set_size(tdot, 6, 6);
    lv_obj_set_style_radius(tdot, LV_RADIUS_CIRCLE, 0);
    lv_obj_set_style_bg_color(tdot, col(inc_accent_hex_), 0);
    lv_obj_set_style_bg_opa(tdot, LV_OPA_COVER, 0);

    lv_obj_t *tlbl = lv_label_create(inc_top_row_);
    lv_obj_set_style_text_font(tlbl, &font_ui_14, 0);
    lv_obj_set_style_text_color(tlbl, col(0xA5A6B5), 0);
    lv_label_set_text(tlbl, "来自云端");

    auto open_cb = [](lv_event_t *e) {
        auto *self = static_cast<ScreenDoodleMail *>(lv_event_get_user_data(e));
        if (!self || !self->inc_overlay_ || self->inc_opening_) return;
        if (!self->inc_anim_timer_) {
            self->finish_incoming_open();
            return;
        }
        self->inc_opening_ = true;
        self->inc_open_us_ = esp_timer_get_time();
        /* Disable buttons immediately to prevent double taps during unseal choreography */
        if (self->inc_btn_later_) lv_obj_remove_flag(self->inc_btn_later_, LV_OBJ_FLAG_CLICKABLE);
        if (self->inc_btn_open_) lv_obj_remove_flag(self->inc_btn_open_, LV_OBJ_FLAG_CLICKABLE);
        if (self->inc_hero_img_) lv_obj_remove_flag(self->inc_hero_img_, LV_OBJ_FLAG_CLICKABLE);
    };

    /* Native AA PSRAM Hero Canvas (220x176 = 75.6 KiB temp PSRAM, freed on close) */
    const size_t hbytes = static_cast<size_t>(kHeroW) * kHeroH * sizeof(uint16_t);
    inc_hero_buf_ = static_cast<uint16_t *>(
        heap_caps_aligned_alloc(64, (hbytes + 63u) & ~63u, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
    if (inc_hero_buf_) {
        render_incoming_hero(inc_hero_buf_, 0.02f, 0.0f, inc_accent_hex_);
        inc_hero_dsc_ = {};
        inc_hero_dsc_.header.magic = LV_IMAGE_HEADER_MAGIC;
        inc_hero_dsc_.header.cf = LV_COLOR_FORMAT_RGB565;
        inc_hero_dsc_.header.w = kHeroW;
        inc_hero_dsc_.header.h = kHeroH;
        inc_hero_dsc_.header.stride = kHeroW * 2;
        inc_hero_dsc_.data_size = hbytes;
        inc_hero_dsc_.data = reinterpret_cast<const uint8_t *>(inc_hero_buf_);

        inc_hero_img_ = lv_image_create(inc_overlay_);
        lv_image_set_src(inc_hero_img_, &inc_hero_dsc_);
        lv_obj_set_pos(inc_hero_img_, (kScr - kHeroW) / 2, 42);
        lv_obj_add_flag(inc_hero_img_, LV_OBJ_FLAG_CLICKABLE);
        lv_obj_remove_flag(inc_hero_img_, LV_OBJ_FLAG_SCROLLABLE);
        lv_obj_add_event_cb(inc_hero_img_, open_cb, LV_EVENT_SHORT_CLICKED, this);
    }

    /* Crisp watchOS typography hierarchy */
    inc_title_lbl_ = lv_label_create(inc_overlay_);
    lv_obj_set_style_text_font(inc_title_lbl_, &font_ui_20, 0);
    lv_obj_set_style_text_color(inc_title_lbl_, col(0xF5F5F7), 0);
    lv_label_set_text(inc_title_lbl_, "新涂鸦信");
    lv_obj_align(inc_title_lbl_, LV_ALIGN_TOP_MID, 0, 214);
    lv_obj_set_style_opa(inc_title_lbl_, 0, 0);

    char mbuf[48];
    const unsigned sec10 = std::max<unsigned>(3, (meta.duration_ms + 50) / 100);
    std::snprintf(mbuf, sizeof(mbuf), "%u笔 · 约 %u.%us", static_cast<unsigned>(meta.stroke_count), sec10 / 10, sec10 % 10);
    inc_meta_lbl_ = lv_label_create(inc_overlay_);
    lv_obj_set_style_text_font(inc_meta_lbl_, &font_ui_14, 0);
    lv_obj_set_style_text_color(inc_meta_lbl_, col(0xA5A6B5), 0);
    lv_label_set_text(inc_meta_lbl_, mbuf);
    lv_obj_align(inc_meta_lbl_, LV_ALIGN_TOP_MID, 0, 240);
    lv_obj_set_style_opa(inc_meta_lbl_, 0, 0);

    /* WatchOS 11 Dark Titanium & Porcelain White action pills (safe corner r=159.2 <= R_safe 172) */
    auto mk_act = [&](int x, const char *txt, uint32_t bg, uint32_t press_bg, uint32_t border_hex,
                      uint32_t fg, lv_event_cb_t cb) -> lv_obj_t * {
        lv_obj_t *b = lv_obj_create(inc_overlay_);
        watch_ui::style_card(b, bg, 22, 0);
        if (border_hex) {
            lv_obj_set_style_border_width(b, 1, 0);
            lv_obj_set_style_border_color(b, col(border_hex), 0);
        }
        lv_obj_set_style_bg_color(b, col(press_bg), LV_STATE_PRESSED);
        lv_obj_set_size(b, 98, 44);
        lv_obj_set_pos(b, x, 266);
        lv_obj_set_style_opa(b, 0, 0);
        lv_obj_set_ext_click_area(b, 4);
        lv_obj_add_flag(b, LV_OBJ_FLAG_CLICKABLE);
        lv_obj_remove_flag(b, LV_OBJ_FLAG_SCROLLABLE);
        lv_obj_add_event_cb(b, cb, LV_EVENT_SHORT_CLICKED, this);
        lv_obj_t *l = lv_label_create(b);
        lv_obj_set_style_text_font(l, &font_ui_20, 0);
        lv_obj_set_style_text_color(l, col(fg), 0);
        lv_label_set_text(l, txt);
        lv_obj_center(l);
        return b;
    };
    inc_btn_later_ = mk_act(76, "稍后", 0x1C1C1E, 0x2C2C30, 0x303036, 0xD1D1D6, [](lv_event_t *e) {
        auto *self = static_cast<ScreenDoodleMail *>(lv_event_get_user_data(e));
        if (self && !self->inc_opening_) self->hide_incoming_overlay(true);
    });
    inc_btn_open_ = mk_act(186, "打开", 0xF5F5F7, 0xC7C7CC, 0, 0x0B0B0D, open_cb);

    /* Smooth 33 fps timer driving entrance spring, idle ripples/levitation, flap unseal & black iris */
    inc_anim_timer_ = lv_timer_create([](lv_timer_t *tm) {
        auto *self = static_cast<ScreenDoodleMail *>(lv_timer_get_user_data(tm));
        if (!self || !self->inc_overlay_) return;

        const int64_t now_us = esp_timer_get_time();
        const float t_sec = std::max(0.0f, static_cast<float>(now_us - self->inc_show_us_) * 1e-6f);

        float open_p = 0.0f;
        float open_ms = 0.0f;
        if (self->inc_opening_) {
            open_ms = std::max(0.0f, static_cast<float>(now_us - self->inc_open_us_) * 1e-3f);
            open_p = std::clamp(open_ms / 195.0f, 0.0f, 1.0f);

            const lv_opa_t fade_opa = static_cast<lv_opa_t>(
                std::clamp(static_cast<int>((1.0f - open_p * 1.25f) * 255.0f), 0, 255));
            auto set_o = [fade_opa](lv_obj_t *o) {
                if (o) lv_obj_set_style_opa(o, fade_opa, 0);
            };
            set_o(self->inc_top_row_);
            set_o(self->inc_title_lbl_);
            set_o(self->inc_meta_lbl_);
            set_o(self->inc_btn_later_);
            set_o(self->inc_btn_open_);

            if (open_ms >= 150.0f) {
                if (!self->inc_iris_) {
                    self->inc_iris_ = lv_obj_create(self->inc_overlay_);
                    lv_obj_remove_style_all(self->inc_iris_);
                    lv_obj_set_style_radius(self->inc_iris_, LV_RADIUS_CIRCLE, 0);
                    lv_obj_set_style_bg_color(self->inc_iris_, col(0x000000), 0);
                    lv_obj_set_style_bg_opa(self->inc_iris_, LV_OPA_COVER, 0);
                    lv_obj_remove_flag(self->inc_iris_, static_cast<lv_obj_flag_t>(LV_OBJ_FLAG_CLICKABLE | LV_OBJ_FLAG_SCROLLABLE));
                    lv_obj_move_foreground(self->inc_iris_);
                }
                const float ip = std::clamp((open_ms - 150.0f) / 190.0f, 0.0f, 1.0f);
                const float ie = (ip < 0.5f) ? (4.0f * ip * ip * ip)
                                             : (1.0f - std::pow(-2.0f * ip + 2.0f, 3.0f) * 0.5f);
                const int sz = static_cast<int>(28.0f + ie * 496.0f);
                lv_obj_set_size(self->inc_iris_, sz, sz);
                lv_obj_set_pos(self->inc_iris_, 180 - sz / 2, 138 - sz / 2);
            }

            if (open_ms >= 355.0f) {
                self->finish_incoming_open();
                return;
            }
        } else {
            /* Subtle fade-in of text & pills synchronized with envelope spring (zero redraw once settled) */
            const lv_opa_t in_opa = static_cast<lv_opa_t>(
                std::clamp(static_cast<int>((t_sec - 0.06f) / 0.24f * 255.0f), 0, 255));
            if (self->inc_title_lbl_ && lv_obj_get_style_opa(self->inc_title_lbl_, LV_PART_MAIN) != in_opa) {
                auto set_o = [in_opa](lv_obj_t *o) {
                    if (o) lv_obj_set_style_opa(o, in_opa, 0);
                };
                set_o(self->inc_top_row_);
                set_o(self->inc_title_lbl_);
                set_o(self->inc_meta_lbl_);
                set_o(self->inc_btn_later_);
                set_o(self->inc_btn_open_);
            }
        }

        if (self->inc_hero_buf_ && self->inc_hero_img_ && open_ms < 320.0f) {
            render_incoming_hero(self->inc_hero_buf_, t_sec, open_p, self->inc_accent_hex_);
            lv_obj_invalidate(self->inc_hero_img_);
        }
    }, 30, this);
    if (!inc_anim_timer_) {
        // No animation budget: keep the message actionable, not transparent.
        for (auto *o : {inc_top_row_, inc_title_lbl_, inc_meta_lbl_, inc_btn_later_, inc_btn_open_}) {
            if (o) lv_obj_set_style_opa(o, LV_OPA_COVER, 0);
        }
        if (inc_hero_buf_ && inc_hero_img_) {
            render_incoming_hero(inc_hero_buf_, 1.0f, 0.0f, inc_accent_hex_);
            lv_obj_invalidate(inc_hero_img_);
        }
    }
}

void ScreenDoodleMail::finish_incoming_open()
{
    // A higher-priority dialog may have arrived during the unseal animation.
    if (other_top_modal(lv_layer_top(), inc_overlay_)) {
        hide_incoming_overlay(false);
        return;
    }
    const uint64_t target_id = inc_letter_id_;
    const bool from_em = inc_was_emote_;
    hide_incoming_overlay(false);
    set_pending_entry(EntryMode::Replay, target_id, from_em);
    Display::get_instance().open_doodle_mail_direct(target_id, false);
    if (!active_ && from_em) Display::get_instance().force_lvgl_overlay(false);
}
