// SPDX-License-Identifier: Apache-2.0
#pragma once
#include <atomic>
#include <cstdint>
#include <initializer_list>

namespace esp_brookesia::expression::island {
enum class Item : uint8_t { Clock, Monitor, Binding, Update, Timer, Music, Download, Network, Voice, Notice, Power };
// Alpha coverage for the two text runs only. Filled once by LVGL on its own
// thread, then handed to the GFX compositor for the life of one power toast.
struct ChargeLabel {
    static constexpr int width = 158, height = 24;
    uint8_t pixels[height][width]{};
    bool full = false;
    static constexpr int duration_ms = 2400;
    static constexpr int brightness(int ms)
    {
        // Two smooth dips after the initial spring, then hold steady.
        for (const int center : {510, 970}) {
            const int d = ms > center ? ms - center : center - ms;
            if (d < 170) return 32 + (223 * d) / 170;
        }
        return 255;
    }
};
// Centerline shared by the GFX compositor, gesture hit test and LVGL transition.
inline constexpr int center_y = 64;
inline constexpr int clock_half = 60;
inline constexpr int clock_radius = 20;
inline constexpr int activity_half = 108;
inline constexpr int activity_radius = 21;
inline constexpr int bounce = 4;
inline constexpr int secondary_target = 40;
struct Pair {
    Item primary;
    Item other;
    constexpr uint16_t pack() const { return uint16_t(primary) | (uint16_t(other) << 8); }
    static constexpr Pair from(uint16_t v) { return {Item(v & 255), Item(v >> 8)}; }
};
inline constexpr bool blocks_charge(Pair pair)
{
    auto urgent = [](Item i) {
        return i == Item::Voice || i == Item::Monitor || i == Item::Binding || i == Item::Update;
    };
    return urgent(pair.primary) || urgent(pair.other);
}

// One atomic publication after a successful panel transfer. A tap reads
// the exact same pair and width, even in the middle of the spring.
inline std::atomic<uint32_t> visible{0};
inline std::atomic<uint32_t> sequence{0};
// A new launch invalidates the previous delayed navigation. Published by
// the compositor, consumed by the Display task, never waited on by GFX.
inline std::atomic<uint32_t> launch_ticket{0};
inline std::atomic<uint32_t> presented_ms{0};
inline constexpr uint32_t launch_hold_ms = 1000;
inline constexpr uint32_t link_hold_ms = 500;
inline constexpr uint32_t launch_wait_ms(uint32_t now, uint32_t start, uint32_t presented)
{
    const uint32_t age = now - start;
    if (age >= 2000) return 0; // renderer stopped or its source was suspended
    if (!presented) return age < 1000 ? 1000 - age : 50;
    return now - presented >= launch_hold_ms ? 0 : launch_hold_ms - (now - presented);
}
constexpr uint32_t frame(Pair pair, unsigned half) { return (half << 16) | pair.pack(); }

constexpr unsigned bit(Item item) { return 1u << unsigned(item); }

// A manual selection survives lyric/percentage updates, but a new camera
// session always takes precedence. While viewing, never hide its indicator.
constexpr Pair select(unsigned mask, Item choice, bool new_monitor)
{
    using enum Item;
    const auto first = [](unsigned bits) {
        if (bits & bit(Monitor)) return Monitor;
        if (bits & bit(Notice)) return Notice;
        for (unsigned i = unsigned(Monitor); i <= unsigned(Network); ++i)
            if (bits & (1u << i)) return Item(i);
        return Clock;
    };
    const auto main = !new_monitor && (mask & bit(choice)) ? choice : first(mask);
    return {main, first(mask & ~bit(main))};
}
} // namespace esp_brookesia::expression::island
