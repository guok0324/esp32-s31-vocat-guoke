/*
 * SPDX-FileCopyrightText: 2026 Espressif Systems (Shanghai) CO LTD
 *
 * SPDX-License-Identifier: CC0-1.0
 */
#pragma once

#include <array>
#include <cstdint>
#include <string>

#include "cJSON.h"

namespace watch_game {

enum class GameId : uint8_t {
    G2048 = 0,
    Pin = 1,
    Snake = 2,
    Reflex = 3,
    Schulte = 4,
    Wheel = 5,
    Count = 6,
};

struct RunRecord {
    uint32_t score = 0;   /* 2048:score, Pin:level, Snake:score, Reflex:avg_ms, Schulte:time_cs */
    uint32_t extra = 0;   /* 2048:max_tile, Pin:cleared(0/1), Snake:len, Reflex:hits, Schulte:grid(3/4) */
    uint32_t ts = 0;      /* Unix epoch seconds (0 if unsynced) */
};

struct WheelRecord {
    char result[28]{};
    uint32_t ts = 0;
};

struct GameSummary {
    uint32_t plays = 0;
    uint32_t best = 0;    /* 2048:best_score, Pin:max_level, Snake:best_score, Reflex:best_ms, Schulte:best3_cs */
    uint32_t aux = 0;     /* 2048:best_tile, Pin:total_clears, Snake:best_len, Reflex:best_hits, Schulte:best4_cs */
    uint8_t recent_count = 0;
    std::array<RunRecord, 8> recent{};
};

struct AllStats {
    std::array<GameSummary, 5> games{}; /* G2048..Schulte */
    uint32_t wheel_plays = 0;
    uint8_t wheel_count = 0;
    std::array<WheelRecord, 8> wheel_recent{};
};

struct GlobalEntry {
    uint32_t value = 0;
    char holder[28]{};
    bool is_self = false;
};

struct GlobalBest {
    uint32_t revision = 0; // Local only; incremented under the same lock as the scores.
    bool valid = false;
    uint32_t players = 0;
    GlobalEntry g2048{};
    GlobalEntry pin{};
    GlobalEntry snake{};
    GlobalEntry reflex{};
    GlobalEntry schulte3{};
    GlobalEntry schulte4{};
};

void init();
AllStats snapshot();
GlobalBest global_best();
// Binding changes invalidate the in-memory leaderboard, never the device's own records.
void set_global_best_binding(bool bound, int32_t generation = -1, const char *owner = nullptr);
void set_global_best_from_json(const cJSON *msg);
uint32_t total_plays();
uint8_t pin_last_level();
void set_pin_last_level(uint8_t level);

void record_2048(uint32_t score, uint32_t max_tile);
void record_pin(uint32_t level, bool cleared);
void record_snake(uint32_t score, uint32_t length);
void record_reflex(uint32_t avg_ms, uint32_t hits, uint32_t best_single_ms);
void record_schulte(uint8_t grid_n, uint32_t time_cs);
void record_wheel(const std::string &result);
void clear_game(GameId id);

cJSON *to_json();

} // namespace watch_game
