// SPDX-License-Identifier: Apache-2.0
#pragma once
#include <algorithm>
#include <cstdint>
#include <cstring>
#include <cstdlib>
#include <string>
#include <memory>
#include "brookesia/expression_emote/island.hpp"
#include "esp_timer.h"
#include "private/gfx_animation_timers.h"

namespace esp_brookesia::expression {

// The GFX draw buffer belongs to the renderer. Decorate a private strip before
// both synchronous presentation and snapshot capture. x2/y2 are exclusive.
struct StatusIsland {
    uint16_t *strip = nullptr;
    size_t capacity = 0;
    std::string last_text;
    using Item = island::Item;
    island::Pair items{Item::Clock, Item::Clock};
    gfx_timer_handle_t timer = nullptr;
    gfx_disp_t *display = nullptr;
    static constexpr int ClockHalf = island::clock_half;
    static constexpr int ActivityHalf = island::activity_half;
    static constexpr int CenterY = island::center_y;
    // A single item can use the space left by the second activity.
    static constexpr int text_width(bool dual) { return dual ? 134 : 164; }
    static constexpr int text_shift(bool dual) { return dual ? 0 : 10; }
    // GFX draws from the label top. Center the ink, not the 40px asset box.
    static constexpr int ClockTop = CenterY - (29 - 6 - 18 / 2);    // Maison 26
    static constexpr int ActivityTop = CenterY - (25 - 6 - 14 / 2); // Puhui 20
    int start = ClockHalf;
    int goal = ClockHalf;
    int half = ClockHalf;
    int64_t started = 0;

    void dirty()
    {
        brookesia_gfx_refresh_island(display);
    }

    uint32_t notice_id = 0;
    uint32_t last_sequence = 0;
    bool spring = false;
    // During the two flashes the regular items, text and ticker keep
    // updating underneath. Even a lyric change cannot restart this timer.
    std::unique_ptr<island::ChargeLabel> charge;
    int light = 255;
    island::Pair showing() const
    {
        return charge ? island::Pair{Item::Power, Item::Clock} : items;
    }

    void animate(int target, bool bounce)
    {
        start = half;
        goal = target;
        spring = bounce;
        started = esp_timer_get_time();
        if (timer) gfx_timer_resume(timer);
        else half = target;
        dirty();
    }

    void end_charge()
    {
        if (!charge) return;
        charge.reset();
        animate(items.primary == Item::Clock ? ClockHalf : ActivityHalf, false);
    }

    bool power_hint(emote_handle_t native, std::unique_ptr<island::ChargeLabel> label)
    {
        if (!label) {
            end_charge();
            return true;
        }
        if (!strip || island::blocks_charge(items)) return false;
        ensure_timer(native);
        if (!timer) return false;
        charge = std::move(label);
        light = 255;
        animate(ActivityHalf, true);
        return true;
    }

    void tick()
    {
        // Only animate this small strip. Absolute time keeps the motion bounded
        // even when the compositor drops ticks under audio or camera load.
        const int ms = int(std::clamp<int64_t>((esp_timer_get_time() - started) / 1000,
                                                0, island::ChargeLabel::duration_ms));
        if (charge && ms >= island::ChargeLabel::duration_ms) {
            end_charge();
            return;
        }
        const int old_half = half;
        const int old_light = light;
        if (charge) light = island::ChargeLabel::brightness(ms);
        const int keys[] = {start, start - 6, goal + island::bounce, goal - 2, goal + 1, goal};
        const int times[] = {0, 48, 144, 208, 264, 320};
        if (ms >= 320) {
            half = goal;
            if (!charge) gfx_timer_pause(timer);
        } else if (spring) {
            int i = 0;
            while (ms >= times[i + 1]) ++i;
            const float u = float(ms - times[i]) / (times[i + 1] - times[i]);
            half = int(keys[i] + (keys[i + 1] - keys[i]) * u * u * (3 - 2 * u) + 0.5f);
        } else {
            const float v = 1 - std::min(ms, 208) / 208.0f;
            half = int(goal + (start - goal) * v * v * v + 0.5f);
            if (ms >= 208) gfx_timer_pause(timer);
        }
        half = std::clamp(half, ClockHalf - 6, ActivityHalf + island::bounce);
        if (!charge || old_half != half || old_light != light) dirty();
    }

    void ensure_timer(emote_handle_t native)
    {
        if (!display) display = native->gfx_disp;
        if (!timer) {
            timer = gfx_timer_create(native->gfx_handle, [](void *p) {
                static_cast<StatusIsland *>(p)->tick();
            }, 26, this);
            if (timer) gfx_timer_pause(timer);
        }
    }

    void change(emote_handle_t native, island::Pair next, uint32_t notice = 0)
    {
        if (!strip) return;
        ensure_timer(native);
        const int target = next.primary == Item::Clock ? ClockHalf : ActivityHalf;
        const bool changed = next.pack() != items.pack();
        const bool fresh = (notice && notice_id != notice) ||
            (next.primary != Item::Clock && next.primary != items.primary && next.primary != items.other) ||
            (next.other != Item::Clock && next.other != items.primary && next.other != items.other);
        notice_id = notice;
        items = next;
        if (charge) {
            if (!island::blocks_charge(next)) return;
            charge.reset();
            animate(target, true);
        } else if (target != goal || fresh) {
            animate(target, fresh);
        } else if (changed) dirty();
    }

    // Compact 10x10, two-pixel strokes. No dependency on font icon coverage.
    static bool symbol(Item item, int x, int y)
    {
        if (x < 0 || y < 0 || x >= 20 || y >= 20) return false;
        constexpr uint16_t icons[][10] = {
            {}, // Clock also denotes an absent secondary activity.
            {0,0,0x3f0,0x21b,0x215,0x215,0x21b,0x3f0,0,0},
            {0x78,0x84,0x84,0x84,0x84,0x78,0,0xfc,0x102,0x102},
            {0x30,0x30,0x30,0x30,0x132,0xb4,0x78,0x30,0,0x1fe},
            {0x78,0,0x78,0x84,0x132,0x132,0x11a,0x102,0x84,0x78},
            {0,0x07e,0x07e,0x042,0x042,0x042,0x04e,0x1ce,0x1c0,0},
            {0x30,0x30,0x30,0x30,0x132,0xb4,0x78,0x30,0,0x1fe},
            {0,0xfc,0x303,0,0x78,0x84,0,0x30,0x30,0},
            {0x30,0x78,0x78,0x78,0x78,0x132,0x84,0x78,0x30,0x78},
            {0x30,0x78,0x84,0x84,0x84,0x84,0x102,0x1fe,0,0x30}
        };
        if (static_cast<unsigned>(item) >= sizeof(icons) / sizeof(*icons)) return false;
        return (icons[static_cast<unsigned>(item)][y / 2] & (512 >> (x / 2))) != 0;
    }

    // A single 20px mark. The solid check and tapered bolt work without an
    // icon font. Supersample 2x2 only over the mark, never the whole display.
    static int power_mark(bool full, int x, int y)
    {
        if (unsigned(x) >= 20 || unsigned(y) >= 20) return 0;
        int n = 0;
        for (int u = x * 2 - 20; u <= x * 2 - 19; ++u) {
            for (int v = y * 2 - 20; v <= y * 2 - 19; ++v) {
                if (full) {
                    const bool tick = (u >= -11 && u <= -2 && std::abs(v - u - 8) <= 3) ||
                                      (u >= -4 && u <= 10 && std::abs(v + u - 2) <= 3);
                    n += u*u + v*v <= 18*18 && !tick;
                } else {
                    n += (v >= -20 && v <= 2 && 4*u >= -3*v-50 && 5*u <= 12-v) ||
                         (v >= -3 && v <= 19 && 4*u <= 49-3*v && 5*u >= -13-v);
                }
            }
        }
        return n;
    }

    const void *compose(int x1, int y1, int x2, int y2, const void *data, bool swap) const
    {
        if (!data || !strip || x1 < 0 || y1 < 0 || x2 > 360 || y2 > 360 ||
            x2 <= x1 || y2 <= y1 || x2 <= 68 || x1 >= 292 || y2 <= 43 || y1 >= 85) return data;
        const int stride = x2 - x1;
        const size_t count = size_t(stride) * (y2 - y1);
        if (count > capacity) return data;
        std::memcpy(strip, data, count * sizeof(uint16_t));
        auto color = [swap](uint16_t pixel) { return swap ? __builtin_bswap16(pixel) : pixel; };
        const auto tint = [color](Item item) {
            return color(item == Item::Monitor ? 0x5714 : item == Item::Notice ? 0xFE8D : 0x6EBF);
        };
        const auto fill = color(0x18E4);
        const auto button = color(0x31C8);
        const auto primary = tint(items.primary), secondary = tint(items.other);
        const bool idle = !charge && items.primary == Item::Clock;
        const int radius = idle ? island::clock_radius : island::activity_radius;
        const int right = 180 + half - 21;
        const int icon_x = 180 - half + 11;
        const bool icons = !idle && half >= ActivityHalf - 2;
        for (int y = std::max(CenterY - radius, y1); y < std::min(CenterY + radius, y2); ++y) {
            const int dy = 2 * (y - CenterY) + 1;
            const int dy2 = dy * dy;
            auto *row = strip + (y - y1) * stride;
            if (charge) {
                // Cover the native clock and label while the capsule expands.
                const int left = std::max(68, x1), limit = std::min(292, x2);
                std::fill(row + (left - x1), row + (limit - x1), uint16_t{0});
            }
            for (int x = std::max(180 - half, x1); x < std::min(180 + half, x2); ++x) {
                const int dx = std::max(0, std::abs(x * 2 - 359) - 2 * (half - radius));
                const int r2 = dx * dx + dy2;
                if (r2 > 4 * radius * radius) continue;
                auto &v = row[x - x1];
                if (charge) {
                    // Faint edge against the black watch face. Text anchors at
                    // x=88 and x=246, leaving room for 100% and the green mark.
                    v = color(r2 >= 4 * (radius - 1) * (radius - 1) ? 0x2125 : 0x0020);
                    if (!icons) continue;
                    const int tx = x - 88, ty = y - CenterY + 12;
                    if (unsigned(tx) < island::ChargeLabel::width && unsigned(ty) < island::ChargeLabel::height) {
                        const unsigned a = charge->pixels[ty][tx];
                        if (a) v = color(uint16_t(((a >> 3) << 11) | ((a >> 2) << 5) | (a >> 3)));
                    } else if (int coverage = power_mark(charge->full, x - 252, y - CenterY + 10)) {
                        const int k = (light * coverage + 2) / 4;
                        v = color(uint16_t(((k / 44) << 11) | ((k / 4) << 5) | (k / 12)));
                    }
                    continue;
                }
                // Keep native text, battery and listening artwork foreground.
                if (v) continue;
                v = fill;
                if (!icons) continue;
                if (items.other != Item::Clock && x >= right - 17) {
                    const int bx = 2 * (x - right) + 1;
                    if (bx * bx + dy2 < 34 * 34)
                        v = symbol(items.other, x - right + 10, y - CenterY + 10) ? secondary : button;
                } else if (items.primary != Item::Voice && x < icon_x + 20 &&
                           symbol(items.primary, x - icon_x, y - CenterY + 10)) {
                    v = primary;
                }
            }
        }
        return strip;
    }
};
} // namespace esp_brookesia::expression
