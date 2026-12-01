/*
 * SPDX-FileCopyrightText: 2026 Espressif Systems (Shanghai) CO LTD
 *
 * SPDX-License-Identifier: CC0-1.0
 */
#pragma once

#include <cstdint>
#include "lvgl.h"

namespace watch_ui {

/* Pre-computed opaque pseudo-glass palette over the BlueOS vertical gradient.
 * Using solid RGB565-friendly tones + subtle 1px glass rim avoids per-pixel
 * alpha compositing and PSRAM backdrop reads during 60 FPS animations on ESP32-S31. */
namespace blueos {
constexpr uint32_t C_BG_TOP        = 0x0F2D47; /* luminous icy-blue zenith */
constexpr uint32_t C_BG_BOTTOM     = 0x03080F; /* deep midnight obsidian bottom */
constexpr uint32_t C_GLASS_OFF     = 0x203244; /* frosted circular button (off) */
constexpr uint32_t C_GLASS_PRESS   = 0x334D66; /* instant press feedback */
constexpr uint32_t C_GLASS_CARD    = 0x132436; /* frosted card body */
constexpr uint32_t C_GLASS_CARD_HI = 0x1D354D; /* highlighted/pressed card */
constexpr uint32_t C_GLASS_RIM     = 0x325673; /* 1px icy glass edge highlight */
constexpr uint32_t C_SLIDER_TRACK  = 0x152536; /* capsule slider groove */
constexpr uint32_t C_ACTIVE_BLUE   = 0x1680FF; /* Wi-Fi / BT active blue */
constexpr uint32_t C_MUTE_RED      = 0xF04438; /* mute active red */
constexpr uint32_t C_AI_HERO_BLUE  = 0x1752FF; /* Minus-One XiaoZhi hero card */
constexpr uint32_t C_AI_HERO_RIM   = 0x5282FF; /* hero card top rim */
constexpr uint32_t C_RING_TRACK    = 0x1E344A; /* battery ring track */
constexpr uint32_t C_TEXT_MUTED    = 0x9CB4CC; /* secondary label over blue glow */
} // namespace blueos

/* Applies the zero-PSRAM-read LVGL vertical gradient directly onto `parent`.
 * Replaces the old 259 KB PSRAM bitmap to eliminate ~10-14 ms/frame PSRAM bandwidth
 * overhead and double rendering FPS during swipes and scrolling. */
lv_obj_t *attach_ambient_blue_bg(lv_obj_t *parent);

/* Applies a bright sky-blue Weather gradient (adapting subtly to skycon:
 * sunny/cloudy/rain/night) directly onto `parent` with zero PSRAM texture reads. */
void apply_weather_sky_bg(lv_obj_t *parent, const char *skycon = nullptr);

} // namespace watch_ui
