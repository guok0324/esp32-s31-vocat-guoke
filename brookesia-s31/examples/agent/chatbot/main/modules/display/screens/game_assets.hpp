// Native RGB565 drawing primitives for the round VoCat game hub.
#pragma once

#include <algorithm>
#include <cmath>
#include <cstdint>

namespace game_assets
{
constexpr int kWheelSize = 228;
constexpr int kHubIconSize = 72;

inline uint16_t rgb565(uint32_t hex)
{
    const uint32_t r = (hex >> 16) & 0xFFu;
    const uint32_t g = (hex >> 8) & 0xFFu;
    const uint32_t b = hex & 0xFFu;
    return static_cast<uint16_t>(((r & 0xF8u) << 8) | ((g & 0xFCu) << 3) | (b >> 3));
}

// Coverage only at the edge. The middle of every scanline is a solid RGB565 span.
inline uint16_t blend565(uint16_t bg, uint16_t fg, uint8_t a)
{
    if (a >= 252) return fg;
    if (a <= 3) return bg;
    constexpr uint32_t mask = 0x07E0F81Fu;
    const uint32_t b = (uint32_t(bg) | (uint32_t(bg) << 16)) & mask;
    const uint32_t f = (uint32_t(fg) | (uint32_t(fg) << 16)) & mask;
    const uint32_t out = (b + (((f - b) * ((a + 4u) >> 3)) >> 5)) & mask;
    return uint16_t(out | (out >> 16));
}

inline void coverage(uint16_t &pixel, uint16_t color, float amount, int opacity = 255)
{
    if (amount >= 1.0f && opacity == 255)
        pixel = color;
    else if (amount > 0)
        pixel = blend565(pixel, color, uint8_t(std::min(amount, 1.0f) * opacity + .5f));
}

inline void buf_rect(uint16_t *buf, int w, int h, int x, int y, int rw, int rh, uint16_t color)
{
    const int left = std::max(0, x), right = std::min(w, x + rw);
    if (left >= right) return;
    for (int v = std::max(0, y); v < std::min(h, y + rh); ++v)
        std::fill(buf + v * w + left, buf + v * w + right, color);
}

// Draw a disc, annulus or ellipse. The inner radius is used only for circular rings.
// Approximate distance from a pixel to each edge in its narrow one-pixel fringe.
inline void buf_ellipse(uint16_t *buf, int w, int h, float cx, float cy, float rx, float ry, uint16_t color,
                        uint8_t opacity = 255, int inner = 0)
{
    if (rx <= 0 || ry <= 0 || !opacity) return;
    const float ratio = rx / ry;
    const int y0 = std::max(0, int(cy - ry - .5f)), y1 = std::min(h - 1, int(cy + ry + .5f));
    for (int y = y0; y <= y1; ++y) {
        const float dy = y - cy;
        const float outer2 = rx * rx - dy * dy * ratio * ratio;
        const float grad =
            rx == ry ? rx
                     : std::max(.5f, std::sqrt(std::max(0.f, outer2) + dy * dy * ratio * ratio * ratio * ratio));
        const float reach = std::sqrt(std::max(0.f, outer2 + grad));
        const int x0 = std::max(0, int(cx - reach)), x1 = std::min(w - 1, int(cx + reach));
        const float inner2 = inner * inner - dy * dy;
        const int gap = inner && inner2 > inner ? int(std::sqrt(inner2 - inner)) : 0;
        // Skip the disc interior in bulk. Only the one-pixel fringe needs blending.
        const int solid = !inner && opacity == 255 && outer2 > grad ? int(std::sqrt(outer2 - grad)) : 0;
        uint16_t *row = buf + y * w;
        for (int x = x0; x <= x1; ++x) {
            if (gap && x > cx - gap && x < int(cx + gap)) {
                x = int(cx + gap) - 1;
                continue;
            }
            if (solid && x >= cx - solid && x < cx + solid) {
                const int last = std::min(x1, int(cx + solid));
                std::fill(row + x, row + last + 1, color);
                x = last;
                continue;
            }
            const float dx = x - cx, d2 = dx * dx;
            if (d2 > outer2 - grad)
                coverage(row[x], color, .5f + (outer2 - d2) / (2 * grad), opacity);
            else if (inner && d2 < inner2 + inner)
                coverage(row[x], color, .5f + (d2 - inner2) / (2 * inner), opacity);
            else
                row[x] = opacity == 255 ? color : blend565(row[x], color, opacity);
        }
    }
}

inline void buf_circle(uint16_t *buf, int w, int h, float x, float y, float r, uint16_t c, uint8_t a = 255)
{
    buf_ellipse(buf, w, h, x, y, r, r, c, a);
}

inline void buf_ring(uint16_t *buf, int w, int h, int x, int y, int outer, int inner, uint16_t c, uint8_t a = 255)
{
    buf_ellipse(buf, w, h, x, y, float(outer), float(outer), c, a, inner);
}

// Project along the dominant axis. All samples, including both edges, lie on
// the same unrounded centre line. Endpoint caps are covered by the hub and head.
inline void buf_line(uint16_t *buf, int w, int h, float x0, float y0, float x1, float y1, uint16_t color,
                     float width)
{
    const bool vertical = std::abs(y1 - y0) > std::abs(x1 - x0);
    if (vertical) {
        std::swap(x0, y0);
        std::swap(x1, y1);
    }
    if (x0 > x1) {
        std::swap(x0, x1);
        std::swap(y0, y1);
    }
    if (x1 - x0 < .01f) return;
    const float slope = (y1 - y0) / (x1 - x0);
    const float edge = .5f + .5f * width * std::sqrt(1 + slope * slope);
    for (int u = int(x0 + .5f); u <= int(x1 + .5f); ++u) {
        const float center = y0 + (u - x0) * slope;
        for (int v = int(center - edge); v <= center + edge; ++v) {
            const int x = vertical ? v : u, y = vertical ? u : v;
            if (unsigned(x) < unsigned(w) && unsigned(y) < unsigned(h))
                coverage(buf[y * w + x], color, edge - std::abs(center - v));
        }
    }
}

// Native-size shaded game pieces. Only evaluate curved edges; the flat
// spans do not need a magnified, quantised sprite or another framebuffer.
inline void ivory_face(uint16_t *b, int cx, int cy, int rx, int ry, int radius, uint16_t top, uint16_t bottom)
{
    for (int v = -ry; v <= ry; ++v) {
        const int corner = std::max(0, std::abs(v) - (ry - radius));
        const float half = float(rx - radius) + std::sqrt(float(radius * radius - corner * corner));
        const int span = int(half);
        const uint16_t shade = blend565(top, bottom, (v + ry) * 255 / (ry * 2));
        auto *row = b + (cy + v) * kWheelSize + cx;
        std::fill(row - span + 1, row + span, shade);
        const float edge = half - span;
        coverage(row[-span], shade, edge + .5f);
        coverage(row[span], shade, edge + .5f);
        if (edge > .5f) {
            coverage(row[-span - 1], shade, edge - .5f);
            coverage(row[span + 1], shade, edge - .5f);
        }
    }
}

inline void paint_die(uint16_t *b, int cx, int cy, int face, float sx, float sy)
{
    constexpr int w = kWheelSize;
    const int rx = int(34 * sx + .5f), ry = int(34 * sy + .5f);
    if (cx - rx < 1 || cy - ry < 1 || cx + rx + 1 >= w || cy + ry + 1 >= w) return;
    const int r = std::min(rx, ry) * 3 / 8;
    ivory_face(b, cx, cy, rx, ry, r, rgb565(0xE6DCCD), rgb565(0xACB6C6));
    ivory_face(b, cx, cy - 2, rx - 2, ry - 2, r - 1, rgb565(0xFFFFFF), rgb565(0xD6DAE1));
    ivory_face(b, cx, cy - 2, rx - 4, ry - 4, r - 3, rgb565(0xFFFEF9), rgb565(0xEFE7DA));
    // Bits in reading order from top left. The one and four are vermilion.
    constexpr uint16_t layouts[] = {0x010, 0x101, 0x111, 0x145, 0x155, 0x16D};
    const auto mask = layouts[std::clamp(face, 1, 6) - 1];
    const bool red = face == 1 || face == 4;
    const float size = (face == 1 ? 9.4f : 5.6f);
    for (int i = 0; i < 9; ++i) {
        if (!(mask & (1 << i))) continue;
        const float x = float(cx) + (i % 3 - 1) * 15 * sx;
        const float y = float(cy - 2) + (i / 3 - 1) * 15 * sy;
        const float a = size * sx, h = size * sy;
        buf_ellipse(b, w, w, x, y + 1, a + 1, h + 1, rgb565(0xFFFFFF));
        buf_ellipse(b, w, w, x, y - .4f, a + .45f, h + .45f, red ? rgb565(0x951F32) : rgb565(0x0B1221));
        buf_ellipse(b, w, w, x, y + .8f, a - .6f, h - 1, red ? rgb565(0xF23849) : rgb565(0x1C293E));
        buf_ellipse(b, w, w, x + .2f * a, y + .55f * h, .55f * a, .22f * h,
                    red ? rgb565(0xFF6772) : rgb565(0x394A63));
    }
}

inline void paint_coin(uint16_t *b, int cx, int cy, bool silver, float sx, float sy)
{
    constexpr int w = kWheelSize;
    const auto rim = rgb565(silver ? 0x778DAF : 0xB55B0D);
    const auto field = rgb565(silver ? 0xB4C7E1 : 0xF4B637);
    const auto raised = rgb565(silver ? 0xF8FBFF : 0xFFF0AA);
    const auto glint = rgb565(silver ? 0xFFFFFF : 0xFFF9DD);
    auto oval = [&](float x, float y, float rx, float ry, uint16_t c) {
        buf_ellipse(b, w, w, cx + x * sx, cy + y * sy, rx * sx, ry * sy, c);
    };
    // The coin has a visible metal edge even when it is almost side-on.
    const float thickness = 4.f * (1.f - sx / sy);
    buf_ellipse(b, w, w, cx + thickness, cy + 1, 40 * sx + thickness, 40 * sy, rim);
    oval(0, 0, 40, 40, raised);
    oval(0, 0, 38.4f, 38.4f, field);
    oval(0, 0, 34.2f, 34.2f, rim);
    oval(0, .45f, 33, 33, raised);
    oval(0, 0, 31.5f, 31.5f, field);
    if (sx < .18f) return;
    // Rotate a unit vector instead of calling sin/cos for each rim bead.
    float x = 0, y = -36.4f;
    for (int i = 0; i < 32; ++i) {
        oval(x, y, 1.0f, 1.0f, glint);
        const float nx = x * .9807853f - y * .1950903f;
        y = y * .9807853f + x * .1950903f;
        x = nx;
    }
    if (silver) {
        oval(-3, 1, 19, 19, rim);
        oval(-3, -.5f, 19, 19, raised);
        oval(6, -6, 16, 16, field);
        for (int i = 0; i < 2; ++i) {
            const float u = i ? 17 : 9, v = i ? 1 : -11, size = i ? 3 : 6;
            oval(u, v, size, 1.2f, glint);
            oval(u, v, 1.2f, size, glint);
            oval(u, v, size * .44f, size * .44f, glint);
        }
    } else {
        for (int i = 0; i < 5; ++i) {
            const float u = i == 4 ? 0 : (i - 1.5f) * 10.5f;
            const float v = i == 4 ? 10 : (i == 0 || i == 3 ? -5 : -13);
            const float a = i == 4 ? 13 : 4.6f, h = i == 4 ? 10 : 6;
            oval(u, v + 1.4f, a + .4f, h + .4f, rim);
            oval(u, v - .6f, a, h, raised);
            oval(u - a * .25f, v - h * .46f, a * .46f, h * .22f, glint);
        }
    }
}

// These badges are rasterized only on selection, directly into the existing
// 72x72 PSRAM tile. No indexed bitmap, magnification or extra image cache.
inline void draw_badge(uint16_t *b, int game, uint32_t tint, uint32_t accent)
{
    constexpr int w = kHubIconSize;
    const uint16_t white = rgb565(0xF8FCFF), bg = rgb565(tint);
    std::fill_n(b, w * w, bg);
    auto disc = [&](float x, float y, float r, uint32_t c) { buf_circle(b, w, w, x, y, r, rgb565(c)); };
    auto line = [&](float x, float y, float u, float v, uint32_t c, float t) {
        buf_line(b, w, w, x, y, u, v, rgb565(c), t);
    };
    auto tile = [&](int x, int y, int size, int r, uint32_t c) {
        const auto color = rgb565(c);
        buf_rect(b, w, w, x + r, y, size - 2 * r, size, color);
        buf_rect(b, w, w, x, y + r, size, size - 2 * r, color);
        for (int i : {x + r, x + size - r - 1})
            for (int j : {y + r, y + size - r - 1}) buf_circle(b, w, w, i, j, float(r) + .5f, color);
    };
    if (game == 0 || game == 4) {
        const int n = game == 0 ? 2 : 3;
        const int size = game == 0 ? 28 : 18;
        constexpr uint32_t colors[] = {0x12ACEE, 0x8270DF, 0xFF794F, 0xFFBB34};
        for (int i = 0; i < n * n; ++i) {
            const int x = 6 + (i % n) * (size + 3), y = 6 + (i / n) * (size + 3);
            const uint32_t c = game == 0 ? colors[i] : i == 4 ? 0xFFD88C : (i % 2 ? 0x7553EF : 0xA58BFA);
            tile(x, y, size, 5, c);
            line(x + 5, y + 3, x + size - 6, y + 3, 0xDDD6FF, 1.6f);
        }
        if (game == 0) {
            disc(19.5f, 20, 5, 0xFFFFFF);
            tile(46, 15, 10, 2, 0xFFFFFF);
            for (int i = 0; i < 11; ++i)
                for (int j = -6; j <= 6; ++j)
                    coverage(b[(45 + i) * w + 20 + j], white, .75f + .6f * i - std::abs(j));
            for (int i = 0; i < 5; ++i) {
                const float a = i * 1.25663706f;
                line(50.5f, 51, 50.5f + std::sin(a) * 7, 51 - std::cos(a) * 7, 0xFFFFFF, 4);
            }
        }
    } else if (game == 1) {
        buf_ring(b, w, w, 36, 36, 28, 27, rgb565(0xB9476A));
        for (int i = 0; i < 7; ++i) {
            const float a = i * .8975979f;
            const float x = 36 + std::sin(a) * 27, y = 36 + std::cos(a) * 27;
            line(36, 36, x, y, 0xFFDBE7, 1.9f);
            disc(x, y, 4, accent);
            disc(x - 1, y - 1, 1.3f, 0xFFE4EB);
        }
        disc(36, 36, 13, 0xFFF1F7);
        disc(36, 36, 11, 0xFA5078);
        disc(32, 32, 3.6f, 0xFFAAC1);
    } else if (game == 2) {
        for (int i = 0; i < 15; ++i) {
            const float x = 32 + 17 * std::sin(i * .448799f);
            const float y = 59 - i * 3.25f;
            disc(x, y, 4.5f + i * .21f, 0x139554);
            disc(x, y - 1, 3.4f + i * .22f, 0x39D979);
            disc(x - 1, y - 3, 1.6f, 0x91FFAD);
        }
        disc(36, 14, 10, accent);
        for (int y : {10, 18}) {
            disc(39, y, 3.55f, 0xFFFFFF);
            disc(40, y, 2.1f, 0x103240);
        }
        disc(56, 29, 6, 0xFC425E);
        disc(54, 27, 1.6f, 0xFFDDCE);
        line(56, 23, 59, 19, 0x8BF790, 2);
    } else if (game == 3) {
        buf_ring(b, w, w, 36, 36, 25, 23, rgb565(0x2C94BC));
        for (int i = 0; i < 8; ++i) {
            const float a = i * .78539816f;
            disc(36 + std::cos(a) * 27, 36 + std::sin(a) * 27, i == 7 ? 6 : 3, i == 7 ? 0xFFFFFF : accent);
        }
        for (int y = 11; y <= 60; ++y) {
            const float low = y < 39 ? 45 - (y - 11) * .90f : 36 - (y - 39) * .42f;
            const float high = y < 31 ? 45 - (y - 11) * .42f : 53 - (y - 31) * .90f;
            for (int x = int(low); x <= high + 1; ++x)
                coverage(b[y * w + x], rgb565(y < 35 ? 0x70F6FF : 0x15D1F0), .5f + std::min(x - low, high - x));
        }
    } else {
        constexpr uint32_t colors[] = {0xFE658B, 0x976AFF, 0xFF8430, 0x20D0AD, 0x329AFA, 0xFFBD39};
        disc(36, 37, 30, 0xFFE785);
        for (int y = -27; y <= 27; ++y) {
            for (int x = -27; x <= 27; ++x) {
                if (x * x + y * y > 784) continue;
                const int id = std::abs(y) <= std::abs(x) * .57735f ? 0 : (y > 0 ? 1 : 2);
                coverage(b[(37 + y) * w + 36 + x], rgb565(colors[id + (x < 0 ? 3 : 0)]),
                         (784 - x * x - y * y) / 55.f);
            }
        }
        for (int i = 0; i < 6; ++i) {
            const float a = i * 1.04719755f;
            line(36, 37, 36 + std::sin(a) * 28, 37 - std::cos(a) * 28, 0xFFEEA0, 1.6f);
        }
        disc(36, 37, 7, 0xFFF5C9);
        disc(36, 37, 5, accent);
        for (int y = 0; y < 13; ++y)
            for (int x = -7; x <= 7; ++x)
                coverage(b[(2 + y) * w + 36 + x], rgb565(0xFFCF38), 7.f - .54f * y - std::abs(x));
    }
}

} // namespace game_assets
