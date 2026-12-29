/*
 * SPDX-FileCopyrightText: 2026 Espressif Systems (Shanghai) CO LTD
 *
 * SPDX-License-Identifier: CC0-1.0
 */
#include "modules/game/game_stats.hpp"

#include <algorithm>
#include <cstring>
#include <ctime>
#include <mutex>

#include "esp_log.h"
#include "esp_timer.h"
#include "nvs.h"

#include "modules/cloud/cloud_client.hpp"
#include "modules/config/watch_config.hpp"
#include "modules/display/display.hpp"

namespace watch_game {
namespace {

constexpr const char *TAG = "GameStats";
constexpr const char *kNvsNs = "watch_game";
constexpr const char *kNvsKey = "stats_v1";
constexpr const char *kNvsPinLvKey = "pin_lv";
constexpr uint32_t kBlobMagic = 0x56475331u; /* "VGS1" */

struct PersistBlob {
    uint32_t magic = kBlobMagic;
    uint32_t version = 1;
    AllStats stats{};
};

std::mutex s_mu;
AllStats s_stats{};
GlobalBest s_global_best{};
bool s_board_bound = false;
int32_t s_board_generation = -1;
std::string s_board_owner;
uint8_t s_pin_last_level = 1;
bool s_loaded = false;
bool s_saving = false;
bool s_dirty = false;
constexpr int64_t kNvsBackoffUs = 2000000;
int64_t s_retry_after_us = 0; // Read and save failures never overlap: writes require a loaded baseline.

uint32_t now_epoch()
{
    const time_t t = std::time(nullptr);
    return (t > 1700000000) ? static_cast<uint32_t>(t) : 0u;
}

void push_recent(GameSummary &g, uint32_t score, uint32_t extra)
{
    const size_t limit = g.recent.size();
    for (size_t i = std::min<size_t>(g.recent_count, limit - 1); i > 0; --i) {
        g.recent[i] = g.recent[i - 1];
    }
    g.recent[0] = RunRecord{score, extra, now_epoch()};
    if (g.recent_count < limit) {
        ++g.recent_count;
    }
}

bool ensure_loaded_locked()
{
    if (s_loaded) return true;
    if (esp_timer_get_time() < s_retry_after_us) return false;
    PersistBlob blob{};
    uint8_t saved_pin_lv = 1;
    bool ok = watch_config::run_on_internal_stack([&blob, &saved_pin_lv]() -> bool {
        nvs_handle_t h = 0;
        const esp_err_t opened = nvs_open(kNvsNs, NVS_READONLY, &h);
        if (opened == ESP_ERR_NVS_NOT_FOUND) return true;
        if (opened != ESP_OK) return false;
        uint8_t lv = 1;
        const esp_err_t pin = nvs_get_u8(h, kNvsPinLvKey, &lv);
        if (pin == ESP_OK && lv >= 1 && lv <= 12) saved_pin_lv = lv;
        size_t sz = sizeof(blob);
        const esp_err_t err = nvs_get_blob(h, kNvsKey, &blob, &sz);
        nvs_close(h);
        if (pin != ESP_OK && pin != ESP_ERR_NVS_NOT_FOUND) return false;
        return err == ESP_ERR_NVS_NOT_FOUND ||
               (err == ESP_OK && sz == sizeof(blob) && blob.magic == kBlobMagic && blob.version == 1);
    });
    if (!ok) {
        s_retry_after_us = esp_timer_get_time() + kNvsBackoffUs;
        ESP_LOGW(TAG, "Game stats unavailable; preserving NVS until reload");
        return false;
    }
    s_loaded = true;
    s_retry_after_us = 0;
    s_pin_last_level = saved_pin_lv;
    for (auto &g : blob.stats.games) {
        if (g.recent_count > g.recent.size()) g.recent_count = static_cast<uint8_t>(g.recent.size());
    }
    if (blob.stats.wheel_count > blob.stats.wheel_recent.size()) {
        blob.stats.wheel_count = static_cast<uint8_t>(blob.stats.wheel_recent.size());
    }
    for (auto &record : blob.stats.wheel_recent) record.result[sizeof(record.result) - 1] = '\0';
    s_stats = blob.stats;
    return true;
}

void schedule_persist_and_sync(bool changed = true)
{
    // Coalesce bursts and keep exactly one writer. A late worker must
    // never undo a clear or overwrite a newer selected level.
    {
        std::lock_guard<std::mutex> lock(s_mu);
        if (changed) s_dirty = true;
        if (!s_loaded || !s_dirty || s_saving || esp_timer_get_time() < s_retry_after_us) return;
        s_saving = true;
    }
    if (Display::get_instance().post_backend_task([]() {
        while (true) {
            PersistBlob blob{};
            uint8_t level;
            {
                std::lock_guard<std::mutex> lock(s_mu);
                blob.stats = s_stats;
                level = s_pin_last_level;
                s_dirty = false;
            }
            const bool saved = watch_config::run_on_internal_stack([&blob, level]() -> bool {
                nvs_handle_t h = 0;
                if (nvs_open(kNvsNs, NVS_READWRITE, &h) != ESP_OK) return false;
                esp_err_t err = nvs_set_blob(h, kNvsKey, &blob, sizeof(blob));
                if (err == ESP_OK) err = nvs_set_u8(h, kNvsPinLvKey, level);
                if (err == ESP_OK) err = nvs_commit(h);
                nvs_close(h);
                return err == ESP_OK;
            });
            if (!saved) ESP_LOGW(TAG, "Failed to persist game stats to NVS");
            std::lock_guard<std::mutex> lock(s_mu);
            if (!saved) {
                s_dirty = true;
                s_retry_after_us = esp_timer_get_time() + kNvsBackoffUs;
                s_saving = false;
                return;
            }
            if (!s_dirty) {
                s_saving = false;
                break;
            }
        }
        watch_cloud::CloudClient::get_instance().push_telemetry_now();
    })) return;
    std::lock_guard<std::mutex> lock(s_mu);
    s_saving = false;
    s_retry_after_us = esp_timer_get_time() + kNvsBackoffUs;
    ESP_LOGW(TAG, "Game save queue unavailable");
}

void copy_utf8_trunc(char *dst, size_t cap, const std::string &src)
{
    if (cap == 0) return;
    size_t n = std::min(src.size(), cap - 1);
    while (n > 0 && (static_cast<unsigned char>(src[n]) & 0xC0) == 0x80) {
        --n;
    }
    if (n > 0) std::memcpy(dst, src.data(), n);
    dst[n] = '\0';
}

} // namespace

void init()
{
    std::lock_guard<std::mutex> lock(s_mu);
    ensure_loaded_locked();
}

AllStats snapshot()
{
    std::unique_lock<std::mutex> lock(s_mu);
    ensure_loaded_locked();
    if (!s_dirty || s_saving || esp_timer_get_time() < s_retry_after_us) return s_stats;
    const AllStats copy = s_stats;
    lock.unlock();
    schedule_persist_and_sync(false); // Retry on a later snapshot, never spin or write NVS here.
    return copy;
}

GlobalBest global_best()
{
    std::lock_guard<std::mutex> lock(s_mu);
    return s_global_best;
}

void set_global_best_binding(bool bound, int32_t generation, const char *owner)
{
    std::lock_guard<std::mutex> lock(s_mu);
    const char *name = bound && owner ? owner : "";
    // Keep a confirmed account's last board on reconnect. With no identity
    // in a legacy welcome we cannot tell whether the binding survived.
    if (bound && s_board_bound && (generation >= 0 || *name) &&
        generation == s_board_generation && s_board_owner == name) return;
    s_board_bound = bound;
    s_board_generation = bound ? generation : -1;
    s_board_owner = name;
    if (s_global_best.valid) {
        const auto next = s_global_best.revision + 1;
        s_global_best = {};
        s_global_best.revision = next;
    }
}

void set_global_best_from_json(const cJSON *msg)
{
    if (!cJSON_IsObject(msg)) return;
    const auto *ok = cJSON_GetObjectItemCaseSensitive(msg, "ok");
    const auto *error = cJSON_GetObjectItemCaseSensitive(msg, "error");
    if ((ok && !cJSON_IsTrue(ok)) || (error && !cJSON_IsNull(error))) return;

    // Reject malformed snapshots as a whole, rather than showing a false empty board.
    auto read_uint = [](const cJSON *n, uint32_t &out) {
        if (!cJSON_IsNumber(n) || !(n->valuedouble >= 0 && n->valuedouble <= UINT32_MAX)) return false;
        out = static_cast<uint32_t>(n->valuedouble);
        return out == n->valuedouble;
    };
    GlobalBest gb{};
    if (!read_uint(cJSON_GetObjectItemCaseSensitive(msg, "players"), gb.players)) return;
    auto parse_entry = [&](const char *key, GlobalEntry &dst) {
        const auto *o = cJSON_GetObjectItemCaseSensitive(msg, key);
        if (!o || cJSON_IsNull(o)) return true;
        if (!cJSON_IsObject(o) || !read_uint(cJSON_GetObjectItemCaseSensitive(o, "v"), dst.value) ||
            (dst.value && !gb.players)) return false;
        const auto *h = cJSON_GetObjectItemCaseSensitive(o, "h");
        const auto *me = cJSON_GetObjectItemCaseSensitive(o, "me");
        if ((h && !cJSON_IsString(h) && !cJSON_IsNull(h)) || (me && !cJSON_IsBool(me))) return false;
        dst.is_self = cJSON_IsTrue(me);
        if (cJSON_IsString(h)) copy_utf8_trunc(dst.holder, sizeof(dst.holder), h->valuestring);
        return true;
    };
    if (!parse_entry("g2048", gb.g2048) || !parse_entry("pin", gb.pin) ||
        !parse_entry("snake", gb.snake) || !parse_entry("reflex", gb.reflex) ||
        !parse_entry("schulte3", gb.schulte3) || !parse_entry("schulte4", gb.schulte4)) return;

    // Legacy snapshots omit both identity fields. If present, each must match.
    const auto *gen = cJSON_GetObjectItemCaseSensitive(msg, "binding_generation");
    const auto *owner = cJSON_GetObjectItemCaseSensitive(msg, "owner");
    std::lock_guard<std::mutex> lock(s_mu);
    if (!s_board_bound || (gen && (!cJSON_IsNumber(gen) || s_board_generation < 0 ||
                                  gen->valuedouble != s_board_generation)) ||
        (owner && (!cJSON_IsString(owner) || s_board_owner != owner->valuestring))) return;
    gb.valid = true;
    gb.revision = s_global_best.revision + 1;
    s_global_best = gb;
}

uint32_t total_plays()
{
    std::lock_guard<std::mutex> lock(s_mu);
    ensure_loaded_locked();
    uint32_t sum = s_stats.wheel_plays;
    for (const auto &g : s_stats.games) sum += g.plays;
    return sum;
}

uint8_t pin_last_level()
{
    std::lock_guard<std::mutex> lock(s_mu);
    ensure_loaded_locked();
    return s_pin_last_level;
}

void set_pin_last_level(uint8_t level)
{
    const uint8_t lv = static_cast<uint8_t>(std::clamp<int>(level, 1, 12));
    {
        std::lock_guard<std::mutex> lock(s_mu);
        if (!ensure_loaded_locked()) return;
        if (s_pin_last_level == lv) return;
        s_pin_last_level = lv;
    }
    schedule_persist_and_sync();
}

void record_2048(uint32_t score, uint32_t max_tile)
{
    if (score == 0 && max_tile <= 4) return;
    {
        std::lock_guard<std::mutex> lock(s_mu);
        if (!ensure_loaded_locked()) return;
        auto &g = s_stats.games[static_cast<size_t>(GameId::G2048)];
        ++g.plays;
        if (score > g.best) g.best = score;
        if (max_tile > g.aux) g.aux = max_tile;
        push_recent(g, score, max_tile);
    }
    schedule_persist_and_sync();
}

void record_pin(uint32_t level, bool cleared)
{
    {
        std::lock_guard<std::mutex> lock(s_mu);
        if (!ensure_loaded_locked()) return;
        auto &g = s_stats.games[static_cast<size_t>(GameId::Pin)];
        ++g.plays;
        if (cleared) {
            ++g.aux;
            if (level > g.best) g.best = level;
        }
        push_recent(g, level, cleared ? 1u : 0u);
    }
    schedule_persist_and_sync();
}

void record_snake(uint32_t score, uint32_t length)
{
    {
        std::lock_guard<std::mutex> lock(s_mu);
        if (!ensure_loaded_locked()) return;
        auto &g = s_stats.games[static_cast<size_t>(GameId::Snake)];
        ++g.plays;
        if (score > g.best) g.best = score;
        if (length > g.aux) g.aux = length;
        push_recent(g, score, length);
    }
    schedule_persist_and_sync();
}

void record_reflex(uint32_t avg_ms, uint32_t hits, uint32_t best_single_ms)
{
    if (hits == 0) return;
    {
        std::lock_guard<std::mutex> lock(s_mu);
        if (!ensure_loaded_locked()) return;
        auto &g = s_stats.games[static_cast<size_t>(GameId::Reflex)];
        ++g.plays;
        const uint32_t ref_ms = best_single_ms > 0 ? best_single_ms : avg_ms;
        if (ref_ms > 0 && (g.best == 0 || ref_ms < g.best)) g.best = ref_ms;
        if (hits > g.aux) g.aux = hits;
        push_recent(g, avg_ms, hits);
    }
    schedule_persist_and_sync();
}

void record_schulte(uint8_t grid_n, uint32_t time_cs)
{
    if (time_cs == 0) return;
    {
        std::lock_guard<std::mutex> lock(s_mu);
        if (!ensure_loaded_locked()) return;
        auto &g = s_stats.games[static_cast<size_t>(GameId::Schulte)];
        ++g.plays;
        if (grid_n == 3) {
            if (g.best == 0 || time_cs < g.best) g.best = time_cs;
        } else {
            if (g.aux == 0 || time_cs < g.aux) g.aux = time_cs;
        }
        push_recent(g, time_cs, grid_n);
    }
    schedule_persist_and_sync();
}

void record_wheel(const std::string &result)
{
    if (result.empty()) return;
    {
        std::lock_guard<std::mutex> lock(s_mu);
        if (!ensure_loaded_locked()) return;
        ++s_stats.wheel_plays;
        const size_t limit = s_stats.wheel_recent.size();
        for (size_t i = std::min<size_t>(s_stats.wheel_count, limit - 1); i > 0; --i) {
            s_stats.wheel_recent[i] = s_stats.wheel_recent[i - 1];
        }
        s_stats.wheel_recent[0] = WheelRecord{};
        copy_utf8_trunc(s_stats.wheel_recent[0].result, sizeof(s_stats.wheel_recent[0].result), result);
        s_stats.wheel_recent[0].ts = now_epoch();
        if (s_stats.wheel_count < limit) {
            ++s_stats.wheel_count;
        }
    }
    schedule_persist_and_sync();
}

void clear_game(GameId id)
{
    {
        std::lock_guard<std::mutex> lock(s_mu);
        if (!ensure_loaded_locked()) return;
        if (id == GameId::Wheel) {
            s_stats.wheel_plays = 0;
            s_stats.wheel_count = 0;
            s_stats.wheel_recent = {};
        } else if (static_cast<size_t>(id) < s_stats.games.size()) {
            s_stats.games[static_cast<size_t>(id)] = GameSummary{};
        }
    }
    schedule_persist_and_sync();
}

cJSON *to_json()
{
    {
        std::lock_guard<std::mutex> lock(s_mu);
        if (!ensure_loaded_locked()) return nullptr; // Do not advertise an unread store as an empty one.
    }
    const AllStats st = snapshot();
    cJSON *root = cJSON_CreateObject();
    uint32_t total = st.wheel_plays;
    for (const auto &g : st.games) total += g.plays;
    cJSON_AddNumberToObject(root, "total_plays", total);

    static constexpr const char *kKeys[5] = {"g2048", "pin", "snake", "reflex", "schulte"};
    for (size_t i = 0; i < 5; ++i) {
        const auto &g = st.games[i];
        cJSON *obj = cJSON_AddObjectToObject(root, kKeys[i]);
        cJSON_AddNumberToObject(obj, "plays", g.plays);
        cJSON_AddNumberToObject(obj, "best", g.best);
        cJSON_AddNumberToObject(obj, "aux", g.aux);
        cJSON *rec = cJSON_AddArrayToObject(obj, "recent");
        for (uint8_t k = 0; k < g.recent_count && k < g.recent.size(); ++k) {
            cJSON *item = cJSON_CreateObject();
            cJSON_AddNumberToObject(item, "s", g.recent[k].score);
            cJSON_AddNumberToObject(item, "e", g.recent[k].extra);
            if (g.recent[k].ts > 0) cJSON_AddNumberToObject(item, "t", g.recent[k].ts);
            cJSON_AddItemToArray(rec, item);
        }
    }

    cJSON *w = cJSON_AddObjectToObject(root, "wheel");
    cJSON_AddNumberToObject(w, "plays", st.wheel_plays);
    cJSON *wrec = cJSON_AddArrayToObject(w, "recent");
    for (uint8_t k = 0; k < st.wheel_count && k < st.wheel_recent.size(); ++k) {
        cJSON *item = cJSON_CreateObject();
        cJSON_AddStringToObject(item, "r", st.wheel_recent[k].result);
        if (st.wheel_recent[k].ts > 0) cJSON_AddNumberToObject(item, "t", st.wheel_recent[k].ts);
        cJSON_AddItemToArray(wrec, item);
    }
    return root;
}

} // namespace watch_game
