#pragma once

#include <algorithm>
#include <cstdint>
#include <cstring>

// Shared by the album's still and video viewers. No frame-sized scratch storage.
namespace media_resample
{

struct Size {
    int w, h;
};

inline Size fit(int sw, int sh, int mw, int mh)
{
    if (sw <= mw && sh <= mh) return {sw, sh};
    const int height = sh * mw / sw;
    if (height <= mh) return {mw, std::max(1, height)};
    return {std::max(1, sw * mh / sh), mh};
}

// Round up in LVGL 8.8 units, so the short edge fills the glass with no black seam.
// Preserve useful magnification when a square photo already fills the panel.
inline float fill_zoom(int w, int h)
{
    const int short_edge = std::min(w, h);
    if (short_edge <= 0) return 1.0f;
    const int scale = (360 * 256 + short_edge - 1) / short_edge;
    return scale <= 269 ? 1.8f : std::min(scale, 640) / 256.0f;
}

// Integrate the exact pixel footprint. Coordinates in units of 1/dw and 1/dh
// keep the weights integral and their sum constant even for 1280x720 -> 360x202.
// Decoder limit is 2560x1920, so 63 * sw * sh fits in uint32_t.
inline void photo(const uint16_t *src, int sw, int sh, int stride, uint16_t *dst, int dw, int dh)
{
    if (sw == dw && sh == dh) {
        for (int y = 0; y < dh; ++y) std::memcpy(dst + y * dw, src + y * stride, dw * sizeof(*src));
        return;
    }
    const uint32_t area = sw * sh;
    for (int y = 0; y < dh; ++y) {
        const int top = y * sh, bottom = top + sh;
        const int sy0 = top / dh;
        int sx0 = 0;
        for (int x = 0; x < dw; ++x) {
            const int left = x * sw, right = left + sw;
            const int sx1 = right / dw;
            uint32_t r = area / 2, g = area / 2, b = area / 2;
            for (int sy = sy0; sy * dh < bottom; ++sy) {
                const int wy = std::min(bottom, (sy + 1) * dh) - std::max(top, sy * dh);
                const auto *line = src + sy * stride;
                for (int sx = sx0; sx * dw < right; ++sx) {
                    const int wx = std::min(right, (sx + 1) * dw) - std::max(left, sx * dw);
                    const uint32_t weight = wx * wy;
                    const uint16_t p = line[sx];
                    r += (p >> 11) * weight;
                    g += ((p >> 5) & 63u) * weight;
                    b += (p & 31u) * weight;
                }
            }
            *dst++ = static_cast<uint16_t>(((r / area) << 11) | ((g / area) << 5) | (b / area));
            sx0 = sx1;
        }
    }
}

// Pixel-centred linear interpolation, with both taps clamped to the selected crop.
// At the right/bottom border use the last pair with a weight of 256.
struct Tap {
    uint16_t first;
    uint16_t frac;
    int nearest() const { return first + (frac >= 128); }
};

inline Tap tap(int i, int output, int origin, int count)
{
    const uint32_t center = (2u * i + 1) * count;
    const int pos = std::clamp(static_cast<int>((center / output) * 128 + (center % output) * 128 / output) - 128,
                               0, (count - 1) * 256);
    const int first = std::min(pos >> 8, std::max(0, count - 2));
    return {static_cast<uint16_t>(origin + first), static_cast<uint16_t>(pos - first * 256)};
}

inline int luma(const uint8_t *row0, const uint8_t *row1, Tap x, int fy)
{
    const int i = x.first;
    const int top = (row0[i] << 8) + (row0[i + 1] - row0[i]) * x.frac;
    const int bottom = (row1[i] << 8) + (row1[i + 1] - row1[i]) * x.frac;
    return ((top << 8) + (bottom - top) * fy + 32768) >> 16;
}

inline uint16_t mix565(uint16_t a, uint16_t b, int frac)
{
    // Separate lanes so blue never carries into green or red.
    const uint32_t w = (frac + 4) >> 3;
    const uint32_t rb = ((a & 0xf81fu) * (32 - w) + (b & 0xf81fu) * w + 0x8010u) >> 5;
    const uint32_t green = ((a & 0x07e0u) * (32 - w) + (b & 0x07e0u) * w + 0x200u) >> 5;
    return static_cast<uint16_t>((rb & 0xf81fu) | (green & 0x07e0u));
}

inline void video(const uint16_t *src, int stride, int cw, int ch, uint16_t *dst, int dw, int dh)
{
    Tap cols[360];
    if (dw > 360 || cw < 1 || ch < 1) return;
    for (int x = 0; x < dw; ++x) cols[x] = tap(x, dw, 0, cw);
    const int dx = cw > 1 ? 1 : 0;
    for (int y = 0; y < dh; ++y) {
        const Tap v = tap(y, dh, 0, ch);
        const auto *a = src + v.first * stride;
        const auto *b = ch > 1 ? a + stride : a;
        for (int x = 0; x < dw; ++x) {
            const int i = cols[x].first;
            *dst++ = mix565(mix565(a[i], a[i + dx], cols[x].frac), mix565(b[i], b[i + dx], cols[x].frac), v.frac);
        }
    }
}

} // namespace media_resample
