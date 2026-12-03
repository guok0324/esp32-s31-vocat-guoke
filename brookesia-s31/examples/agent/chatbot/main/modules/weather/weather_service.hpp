/*
 * SPDX-FileCopyrightText: 2026 Espressif Systems (Shanghai) CO LTD
 *
 * SPDX-License-Identifier: CC0-1.0
 */
#pragma once

#include <cstdint>
#include <string>
#include <vector>

namespace watch_weather {

struct CityEntry {
    std::string name;
    double lon = 0.0;
    double lat = 0.0;
    /* Cached summary for the City Switcher cards (Photo 6) */
    bool has_cache = false;
    int cached_temp = 0;
    int cached_min = 0;
    int cached_max = 0;
    std::string cached_skycon;
};

struct HourlyPoint {
    std::string hhmm;       // e.g. "16:00"
    int temp = 0;
    std::string skycon;     // Caiyun skycon key
};

struct DailyPoint {
    std::string date_label; // e.g. "今天", "明天", "周五"
    int min_temp = 0;
    int max_temp = 0;
    std::string skycon;
};

struct LifeIndexItem {
    std::string index;
    std::string desc;
};

struct WeatherSnapshot {
    bool valid = false;
    bool fetching = false;
    std::string error;
    int64_t updated_us = 0;

    int active_city_index = 0;
    std::string city_name;
    double lon = 0.0;
    double lat = 0.0;

    /* Realtime */
    int temp = 0;
    int apparent_temp = 0;
    int min_temp = 0;
    int max_temp = 0;
    int humidity_pct = 0;
    std::string skycon;        // e.g. "CLOUDY", "CLEAR_DAY", "FOG"
    std::string skycon_cn;     // e.g. "多云", "晴", "雾"
    float wind_speed_kmh = 0.0f;
    float wind_dir_deg = 0.0f;
    std::string wind_dir_cn;   // e.g. "南风"
    int wind_level = 0;        // Beaufort 0..12
    int aqi_chn = 0;
    std::string aqi_desc;      // e.g. "良"
    int pm25 = 0;
    int uv_index = 0;
    std::string uv_desc;       // e.g. "弱"

    /* 4 Life Indices from daily.life_index */
    LifeIndexItem dressing{};
    LifeIndexItem comfort{};
    LifeIndexItem cold_risk{};
    LifeIndexItem car_washing{};

    std::vector<HourlyPoint> hourly; // up to 24 points
    std::vector<DailyPoint> daily;   // up to 5 days
};

/* Helpers for Caiyun skycon / wind formatting */
std::string skycon_to_cn(const std::string &skycon);
std::string wind_dir_to_cn(float deg);
int wind_speed_to_beaufort(float kmh);

class WeatherService {
public:
    static constexpr size_t kMaxCities = 6;

    static WeatherService &get_instance();

    void init();

    /* Non-blocking snapshot of current weather & city list */
    WeatherSnapshot snapshot() const;
    std::vector<CityEntry> cities() const;
    int active_city_index() const;

    /* Trigger async background fetch via Caiyun v2.6 API */
    bool request_refresh(bool force = false);

    /* Synchronous fetch (used by MCP / Web API when fresh data is needed) */
    bool fetch_now_sync();

    /* City management (persisted to NVS on internal-SRAM stack) */
    bool select_city(int index, bool auto_refresh = true);
    bool add_city(const std::string &name, double lon, double lat, bool select_new = false);
    bool remove_city(int index);

private:
    WeatherService() = default;
    void load_nvs();
    bool save_nvs_locked();
    bool drain_refresh();
    bool do_fetch_city(int city_idx);

    bool initialized_ = false;
};

} // namespace watch_weather
