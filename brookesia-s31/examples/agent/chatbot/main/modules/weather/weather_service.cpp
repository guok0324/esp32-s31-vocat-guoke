/*
 * SPDX-FileCopyrightText: 2026 Espressif Systems (Shanghai) CO LTD
 *
 * SPDX-License-Identifier: CC0-1.0
 */
#include "modules/weather/weather_service.hpp"

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <mutex>
#include <tuple>

#include "cJSON.h"
#include "esp_crt_bundle.h"
#include "esp_http_client.h"
#include "esp_log.h"
#include "esp_netif.h"
#include "esp_timer.h"
#include "nvs.h"

#include "modules/config/watch_config.hpp"
#include "modules/general_services.hpp"

namespace watch_weather {
namespace {

constexpr const char *TAG = "WatchWeather";
constexpr const char *kNvsNs = "watch_wthr";
constexpr int64_t kAutoRefreshIntervalUs = 30LL * 60LL * 1000000LL; // 30 min
constexpr size_t kMaxRespBytes = 64 * 1024;

std::mutex s_mu;
std::vector<CityEntry> s_cities;
int s_active_idx = 0;
WeatherSnapshot s_snap;
std::atomic<bool> s_fetching{false};
bool s_refresh_pending = false;
esp_timer_handle_t s_periodic_timer = nullptr;

bool has_wifi_ip()
{
    esp_netif_t *netif = esp_netif_get_handle_from_ifkey("WIFI_STA_DEF");
    if (!netif) return false;
    esp_netif_ip_info_t ip{};
    return esp_netif_get_ip_info(netif, &ip) == ESP_OK && ip.ip.addr != 0;
}

std::string format_day_label(const std::string &iso_date, int idx)
{
    if (idx == 0) return "今天";
    if (idx == 1) return "明天";
    if (idx == 2) return "后天";
    int y = 0, m = 0, d = 0;
    if (std::sscanf(iso_date.c_str(), "%d-%d-%d", &y, &m, &d) == 3) {
        struct tm t{};
        t.tm_year = y - 1900;
        t.tm_mon = m - 1;
        t.tm_mday = d;
        t.tm_hour = 12;
        if (mktime(&t) != static_cast<time_t>(-1)) {
            static constexpr const char *kWd[7] = {"周日", "周一", "周二", "周三", "周四", "周五", "周六"};
            return kWd[t.tm_wday % 7];
        }
    }
    return "未来";
}

std::string extract_hhmm(const std::string &iso_dt)
{
    const size_t tpos = iso_dt.find('T');
    if (tpos != std::string::npos && tpos + 5 < iso_dt.size()) {
        return iso_dt.substr(tpos + 1, 5);
    }
    return "--:--";
}

void populate_default_cities_locked()
{
    s_cities.clear();
    auto add = [](const char *n, double lo, double la) {
        CityEntry c{};
        c.name = n;
        c.lon = lo;
        c.lat = la;
        s_cities.push_back(std::move(c));
    };
    add("北京", 116.4074, 39.9042);
    add("上海", 121.4737, 31.2304);
    add("广州", 113.2644, 23.1291);
    add("深圳", 114.0579, 22.5431);
    add("杭州", 120.1551, 30.2741);
    s_active_idx = 0;
}

} // namespace

std::string skycon_to_cn(const std::string &skycon)
{
    if (skycon == "CLEAR_DAY" || skycon == "CLEAR_NIGHT") return "晴";
    if (skycon == "PARTLY_CLOUDY_DAY" || skycon == "PARTLY_CLOUDY_NIGHT") return "多云";
    if (skycon == "CLOUDY") return "阴";
    if (skycon == "LIGHT_HAZE") return "轻度霾";
    if (skycon == "MODERATE_HAZE") return "中度霾";
    if (skycon == "HEAVY_HAZE") return "重度霾";
    if (skycon == "LIGHT_RAIN") return "小雨";
    if (skycon == "MODERATE_RAIN") return "中雨";
    if (skycon == "HEAVY_RAIN") return "大雨";
    if (skycon == "STORM_RAIN") return "暴雨";
    if (skycon == "FOG") return "雾";
    if (skycon == "LIGHT_SNOW") return "小雪";
    if (skycon == "MODERATE_SNOW") return "中雪";
    if (skycon == "HEAVY_SNOW") return "大雪";
    if (skycon == "STORM_SNOW") return "暴雪";
    if (skycon == "DUST") return "浮尘";
    if (skycon == "SAND") return "沙尘";
    if (skycon == "WIND") return "大风";
    return "多云";
}

std::string wind_dir_to_cn(float deg)
{
    while (deg < 0.0f) deg += 360.0f;
    while (deg >= 360.0f) deg -= 360.0f;
    static constexpr const char *kDirs[8] = {
        "北风", "东北风", "东风", "东南风", "南风", "西南风", "西风", "西北风"
    };
    const int idx = static_cast<int>((deg + 22.5f) / 45.0f) % 8;
    return kDirs[idx];
}

int wind_speed_to_beaufort(float kmh)
{
    if (kmh < 1.0f) return 0;
    if (kmh < 6.0f) return 1;
    if (kmh < 12.0f) return 2;
    if (kmh < 20.0f) return 3;
    if (kmh < 29.0f) return 4;
    if (kmh < 39.0f) return 5;
    if (kmh < 50.0f) return 6;
    if (kmh < 62.0f) return 7;
    if (kmh < 75.0f) return 8;
    if (kmh < 89.0f) return 9;
    if (kmh < 103.0f) return 10;
    if (kmh < 118.0f) return 11;
    return 12;
}

WeatherService &WeatherService::get_instance()
{
    static WeatherService inst;
    return inst;
}

void WeatherService::init()
{
    if (initialized_) return;
    initialized_ = true;
    load_nvs();

    esp_timer_create_args_t args{};
    args.callback = [](void *) {
        if (has_wifi_ip()) {
            WeatherService::get_instance().request_refresh(false);
        }
    };
    args.name = "wthr_tick";
    if (esp_timer_create(&args, &s_periodic_timer) == ESP_OK) {
        esp_timer_start_periodic(s_periodic_timer, 60LL * 1000000LL); // check every 60s
    }

    /* Schedule an initial background fetch ~14s after boot once Wi-Fi connects */
    if (auto sched = GeneralServices::get_instance().task_scheduler()) {
        sched->post_delayed([]() {
            if (has_wifi_ip()) {
                WeatherService::get_instance().request_refresh(true);
            }
        }, 14000);
    }
    ESP_LOGI(TAG, "WeatherService initialized (%u cities, active=%d)",
             static_cast<unsigned>(s_cities.size()), s_active_idx);
}

void WeatherService::load_nvs()
{
    std::string raw_json;
    int32_t saved_idx = 0;
    watch_config::run_on_internal_stack([&]() -> bool {
        nvs_handle_t h = 0;
        if (nvs_open(kNvsNs, NVS_READONLY, &h) != ESP_OK) return false;
        size_t len = 0;
        if (nvs_get_str(h, "cities", nullptr, &len) == ESP_OK && len > 2 && len < 1024) {
            raw_json.resize(len, '\0');
            if (nvs_get_str(h, "cities", raw_json.data(), &len) == ESP_OK) {
                while (!raw_json.empty() && raw_json.back() == '\0') raw_json.pop_back();
            } else {
                raw_json.clear();
            }
        }
        (void)nvs_get_i32(h, "active", &saved_idx);
        nvs_close(h);
        return true;
    });

    std::lock_guard<std::mutex> lock(s_mu);
    s_cities.clear();
    if (!raw_json.empty()) {
        if (cJSON *arr = cJSON_Parse(raw_json.c_str())) {
            if (cJSON_IsArray(arr)) {
                cJSON *it = nullptr;
                cJSON_ArrayForEach(it, arr) {
                    if (s_cities.size() >= kMaxCities) break;
                    cJSON *jn = cJSON_GetObjectItemCaseSensitive(it, "n");
                    cJSON *jlo = cJSON_GetObjectItemCaseSensitive(it, "lo");
                    cJSON *jla = cJSON_GetObjectItemCaseSensitive(it, "la");
                    if (cJSON_IsString(jn) && jn->valuestring[0] && cJSON_IsNumber(jlo) && cJSON_IsNumber(jla)) {
                        CityEntry ce;
                        ce.name = jn->valuestring;
                        ce.lon = jlo->valuedouble;
                        ce.lat = jla->valuedouble;
                        s_cities.push_back(std::move(ce));
                    }
                }
            }
            cJSON_Delete(arr);
        }
    }
    if (s_cities.empty()) {
        populate_default_cities_locked();
    }
    s_active_idx = std::clamp<int>(saved_idx, 0, static_cast<int>(s_cities.size()) - 1);
    s_snap.active_city_index = s_active_idx;
    s_snap.city_name = s_cities[s_active_idx].name;
    s_snap.lon = s_cities[s_active_idx].lon;
    s_snap.lat = s_cities[s_active_idx].lat;
}

bool WeatherService::save_nvs_locked()
{
    cJSON *arr = cJSON_CreateArray();
    if (!arr) return false;
    for (const auto &city : s_cities) {
        cJSON *entry = cJSON_CreateObject();
        if (!entry) {
            cJSON_Delete(arr);
            return false;
        }
        cJSON_AddStringToObject(entry, "n", city.name.c_str());
        cJSON_AddNumberToObject(entry, "lo", city.lon);
        cJSON_AddNumberToObject(entry, "la", city.lat);
        cJSON_AddItemToArray(arr, entry);
    }
    char *encoded = cJSON_PrintUnformatted(arr);
    cJSON_Delete(arr);
    if (!encoded) return false;
    const std::string json(encoded);
    cJSON_free(encoded);
    const int32_t active = s_active_idx;
    return watch_config::run_on_internal_stack([&]() -> bool {
        nvs_handle_t h = 0;
        if (nvs_open(kNvsNs, NVS_READWRITE, &h) != ESP_OK) return false;
        const bool saved = nvs_set_str(h, "cities", json.c_str()) == ESP_OK &&
                           nvs_set_i32(h, "active", active) == ESP_OK &&
                           nvs_commit(h) == ESP_OK;
        nvs_close(h);
        return saved;
    });
}

WeatherSnapshot WeatherService::snapshot() const
{
    std::lock_guard<std::mutex> lock(s_mu);
    WeatherSnapshot out = s_snap;
    out.fetching = s_fetching.load(std::memory_order_acquire);
    return out;
}

std::vector<CityEntry> WeatherService::cities() const
{
    std::lock_guard<std::mutex> lock(s_mu);
    return s_cities;
}

int WeatherService::active_city_index() const
{
    std::lock_guard<std::mutex> lock(s_mu);
    return s_active_idx;
}

bool WeatherService::select_city(int index, bool auto_refresh)
{
    {
        std::lock_guard<std::mutex> lock(s_mu);
        if (index < 0 || index >= static_cast<int>(s_cities.size())) {
            return false;
        }
        const auto previous = std::tuple{s_active_idx, s_snap};
        s_active_idx = index;
        const auto &c = s_cities[s_active_idx];
        if (s_snap.city_name != c.name || s_snap.lon != c.lon || s_snap.lat != c.lat) s_snap = {};
        s_snap.active_city_index = s_active_idx;
        s_snap.city_name = c.name;
        s_snap.lon = c.lon;
        s_snap.lat = c.lat;
        if (c.has_cache) {
            s_snap.temp = c.cached_temp;
            s_snap.min_temp = c.cached_min;
            s_snap.max_temp = c.cached_max;
            s_snap.skycon = c.cached_skycon;
            s_snap.skycon_cn = skycon_to_cn(c.cached_skycon);
        }
        if (!save_nvs_locked()) {
            std::tie(s_active_idx, s_snap) = previous;
            return false;
        }
    }
    if (auto_refresh) {
        request_refresh(true);
    }
    return true;
}

bool WeatherService::add_city(const std::string &name, double lon, double lat, bool select_new)
{
    if (name.empty() || lon < -180.0 || lon > 180.0 || lat < -90.0 || lat > 90.0) {
        return false;
    }
    int new_idx = -1;
    {
        std::lock_guard<std::mutex> lock(s_mu);
        const auto previous = std::tuple{s_cities, s_active_idx, s_snap};
        for (size_t i = 0; i < s_cities.size(); ++i) {
            if (s_cities[i].name == name.substr(0, 24) && s_cities[i].lon == lon && s_cities[i].lat == lat) {
                s_cities[i].lon = lon;
                s_cities[i].lat = lat;
                new_idx = static_cast<int>(i);
                break;
            }
        }
        if (new_idx < 0) {
            if (s_cities.size() >= kMaxCities) return false;
            CityEntry ce;
            ce.name = name.substr(0, 24);
            ce.lon = lon;
            ce.lat = lat;
            s_cities.push_back(std::move(ce));
            new_idx = static_cast<int>(s_cities.size()) - 1;
        }
        if (select_new) {
            if (s_active_idx != new_idx) s_snap = {};
            s_active_idx = new_idx;
            s_snap.active_city_index = s_active_idx;
            s_snap.city_name = s_cities[s_active_idx].name;
            s_snap.lon = s_cities[s_active_idx].lon;
            s_snap.lat = s_cities[s_active_idx].lat;
        }
        if (!save_nvs_locked()) {
            std::tie(s_cities, s_active_idx, s_snap) = previous;
            return false;
        }
    }
    if (select_new) {
        request_refresh(true);
    }
    return true;
}

bool WeatherService::remove_city(int index)
{
    bool need_refresh = false;
    {
        std::lock_guard<std::mutex> lock(s_mu);
        if (s_cities.size() <= 1 || index < 0 || index >= static_cast<int>(s_cities.size())) {
            return false;
        }
        const auto previous = std::tuple{s_cities, s_active_idx, s_snap};
        const bool removed_active = (index == s_active_idx);
        s_cities.erase(s_cities.begin() + index);
        if (s_active_idx >= static_cast<int>(s_cities.size())) {
            s_active_idx = static_cast<int>(s_cities.size()) - 1;
        } else if (index < s_active_idx) {
            s_active_idx--;
        }
        s_snap.active_city_index = s_active_idx;
        if (removed_active) {
            s_snap = {};
            s_snap.active_city_index = s_active_idx;
            s_snap.city_name = s_cities[s_active_idx].name;
            s_snap.lon = s_cities[s_active_idx].lon;
            s_snap.lat = s_cities[s_active_idx].lat;
            need_refresh = true;
        }
        if (!save_nvs_locked()) {
            std::tie(s_cities, s_active_idx, s_snap) = previous;
            return false;
        }
    }
    if (need_refresh) request_refresh(true);
    return true;
}

bool WeatherService::request_refresh(bool force)
{
    if (!force) {
        std::lock_guard<std::mutex> lock(s_mu);
        if (s_snap.valid && (esp_timer_get_time() - s_snap.updated_us) < kAutoRefreshIntervalUs) {
            return true;
        }
    }
    std::lock_guard<std::mutex> lock(s_mu);
    if (s_fetching.load()) {
        if (force) s_refresh_pending = true;
        return true;
    }
    const auto sched = GeneralServices::get_instance().task_scheduler();
    if (!sched) return false;
    s_fetching.store(true);
    if (sched->post([]() { WeatherService::get_instance().drain_refresh(); })) return true;
    s_fetching.store(false);
    return false;
}

bool WeatherService::fetch_now_sync()
{
    {
        std::lock_guard<std::mutex> lock(s_mu);
        if (s_fetching.exchange(true)) {
            s_refresh_pending = true;
            return false;
        }
    }
    return drain_refresh();
}

bool WeatherService::drain_refresh()
{
    for (;;) {
        const bool ok = do_fetch_city(active_city_index());
        std::lock_guard<std::mutex> lock(s_mu);
        if (!s_refresh_pending) {
            s_fetching.store(false);
            return ok;
        }
        s_refresh_pending = false;
    }
}

bool WeatherService::do_fetch_city(int city_idx)
{
    const std::string token = watch_config::effective_caiyun_token();
    if (token.empty()) {
        std::lock_guard<std::mutex> lock(s_mu);
        s_snap.error = "请在 Web 总控填入彩云 Key";
        return false;
    }
    if (!has_wifi_ip()) {
        std::lock_guard<std::mutex> lock(s_mu);
        s_snap.error = "Wi-Fi 未连接";
        return false;
    }

    CityEntry target;
    {
        std::lock_guard<std::mutex> lock(s_mu);
        if (city_idx < 0 || city_idx >= static_cast<int>(s_cities.size())) return false;
        target = s_cities[city_idx];
    }

    char url[256];
    std::snprintf(url, sizeof(url),
                  "https://api.caiyunapp.com/v2.6/%s/%.4f,%.4f/weather?dailysteps=5&hourlysteps=24",
                  token.c_str(), target.lon, target.lat);

    std::string body;
    body.reserve(16384);

    esp_http_client_config_t cfg{};
    cfg.url = url;
    cfg.timeout_ms = 9000;
    cfg.crt_bundle_attach = esp_crt_bundle_attach;
    cfg.buffer_size = 2048;
    cfg.buffer_size_tx = 1024;
    cfg.disable_auto_redirect = false;

    esp_http_client_handle_t client = esp_http_client_init(&cfg);
    if (!client) {
        std::lock_guard<std::mutex> lock(s_mu);
        if (s_snap.city_name == target.name && s_snap.lon == target.lon && s_snap.lat == target.lat)
            s_snap.error = "HTTP 客户端初始化失败";
        return false;
    }

    esp_err_t err = esp_http_client_open(client, 0);
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "Caiyun open failed: %s", esp_err_to_name(err));
        esp_http_client_cleanup(client);
        std::lock_guard<std::mutex> lock(s_mu);
        if (s_snap.city_name == target.name && s_snap.lon == target.lon && s_snap.lat == target.lat)
            s_snap.error = "无法连接彩云天气";
        return false;
    }

    (void)esp_http_client_fetch_headers(client);
    const int status = esp_http_client_get_status_code(client);
    char chunk[1024];
    while (body.size() < kMaxRespBytes) {
        const int r = esp_http_client_read(client, chunk, sizeof(chunk));
        if (r <= 0) break;
        body.append(chunk, static_cast<size_t>(r));
    }
    esp_http_client_close(client);
    esp_http_client_cleanup(client);

    if (status != 200 || body.empty()) {
        ESP_LOGW(TAG, "Caiyun HTTP %d (len=%u)", status, static_cast<unsigned>(body.size()));
        std::lock_guard<std::mutex> lock(s_mu);
        if (s_snap.city_name == target.name && s_snap.lon == target.lon && s_snap.lat == target.lat)
            s_snap.error = "天气请求失败(" + std::to_string(status) + ")";
        return false;
    }

    cJSON *root = cJSON_Parse(body.c_str());
    if (!root) {
        std::lock_guard<std::mutex> lock(s_mu);
        if (s_snap.city_name == target.name && s_snap.lon == target.lon && s_snap.lat == target.lat)
            s_snap.error = "天气数据解析失败";
        return false;
    }

    cJSON *jst = cJSON_GetObjectItemCaseSensitive(root, "status");
    cJSON *jres = cJSON_GetObjectItemCaseSensitive(root, "result");
    if (!cJSON_IsString(jst) || std::strcmp(jst->valuestring, "ok") != 0 || !cJSON_IsObject(jres)) {
        cJSON_Delete(root);
        std::lock_guard<std::mutex> lock(s_mu);
        if (s_snap.city_name == target.name && s_snap.lon == target.lon && s_snap.lat == target.lat)
            s_snap.error = "彩云接口返回异常";
        return false;
    }

    WeatherSnapshot next{};
    next.valid = true;
    next.updated_us = esp_timer_get_time();
    next.active_city_index = city_idx;
    next.city_name = target.name;
    next.lon = target.lon;
    next.lat = target.lat;

    /* ---- Realtime ---- */
    if (cJSON *rt = cJSON_GetObjectItemCaseSensitive(jres, "realtime"); cJSON_IsObject(rt)) {
        if (cJSON *v = cJSON_GetObjectItemCaseSensitive(rt, "temperature"); cJSON_IsNumber(v)) {
            next.temp = static_cast<int>(std::lround(v->valuedouble));
        }
        if (cJSON *v = cJSON_GetObjectItemCaseSensitive(rt, "apparent_temperature"); cJSON_IsNumber(v)) {
            next.apparent_temp = static_cast<int>(std::lround(v->valuedouble));
        }
        if (cJSON *v = cJSON_GetObjectItemCaseSensitive(rt, "humidity"); cJSON_IsNumber(v)) {
            next.humidity_pct = std::clamp(static_cast<int>(std::lround(v->valuedouble * 100.0)), 0, 100);
        }
        if (cJSON *v = cJSON_GetObjectItemCaseSensitive(rt, "skycon"); cJSON_IsString(v)) {
            next.skycon = v->valuestring;
            next.skycon_cn = skycon_to_cn(next.skycon);
        }
        if (cJSON *w = cJSON_GetObjectItemCaseSensitive(rt, "wind"); cJSON_IsObject(w)) {
            if (cJSON *s = cJSON_GetObjectItemCaseSensitive(w, "speed"); cJSON_IsNumber(s)) {
                next.wind_speed_kmh = static_cast<float>(s->valuedouble);
                next.wind_level = wind_speed_to_beaufort(next.wind_speed_kmh);
            }
            if (cJSON *d = cJSON_GetObjectItemCaseSensitive(w, "direction"); cJSON_IsNumber(d)) {
                next.wind_dir_deg = static_cast<float>(d->valuedouble);
                next.wind_dir_cn = wind_dir_to_cn(next.wind_dir_deg);
            }
        }
        if (cJSON *aq = cJSON_GetObjectItemCaseSensitive(rt, "air_quality"); cJSON_IsObject(aq)) {
            if (cJSON *p = cJSON_GetObjectItemCaseSensitive(aq, "pm25"); cJSON_IsNumber(p)) {
                next.pm25 = static_cast<int>(std::lround(p->valuedouble));
            }
            if (cJSON *aqi = cJSON_GetObjectItemCaseSensitive(aq, "aqi"); cJSON_IsObject(aqi)) {
                if (cJSON *c = cJSON_GetObjectItemCaseSensitive(aqi, "chn"); cJSON_IsNumber(c)) {
                    next.aqi_chn = static_cast<int>(std::lround(c->valuedouble));
                }
            }
            if (cJSON *desc = cJSON_GetObjectItemCaseSensitive(aq, "description"); cJSON_IsObject(desc)) {
                if (cJSON *c = cJSON_GetObjectItemCaseSensitive(desc, "chn"); cJSON_IsString(c)) {
                    next.aqi_desc = c->valuestring;
                }
            }
        }
        if (cJSON *li = cJSON_GetObjectItemCaseSensitive(rt, "life_index"); cJSON_IsObject(li)) {
            if (cJSON *uv = cJSON_GetObjectItemCaseSensitive(li, "ultraviolet"); cJSON_IsObject(uv)) {
                if (cJSON *idx = cJSON_GetObjectItemCaseSensitive(uv, "index"); cJSON_IsNumber(idx)) {
                    next.uv_index = static_cast<int>(std::lround(idx->valuedouble));
                }
                if (cJSON *desc = cJSON_GetObjectItemCaseSensitive(uv, "desc"); cJSON_IsString(desc)) {
                    next.uv_desc = desc->valuestring;
                }
            }
        }
    }

    /* ---- Hourly (up to 24 points) ---- */
    if (cJSON *hl = cJSON_GetObjectItemCaseSensitive(jres, "hourly"); cJSON_IsObject(hl)) {
        cJSON *temps = cJSON_GetObjectItemCaseSensitive(hl, "temperature");
        cJSON *skys = cJSON_GetObjectItemCaseSensitive(hl, "skycon");
        if (cJSON_IsArray(temps)) {
            const int n = std::min(24, cJSON_GetArraySize(temps));
            next.hourly.reserve(static_cast<size_t>(n));
            for (int i = 0; i < n; ++i) {
                cJSON *ti = cJSON_GetArrayItem(temps, i);
                cJSON *si = cJSON_IsArray(skys) ? cJSON_GetArrayItem(skys, i) : nullptr;
                HourlyPoint pt{};
                if (cJSON *dt = cJSON_GetObjectItemCaseSensitive(ti, "datetime"); cJSON_IsString(dt)) {
                    pt.hhmm = extract_hhmm(dt->valuestring);
                }
                if (cJSON *val = cJSON_GetObjectItemCaseSensitive(ti, "value"); cJSON_IsNumber(val)) {
                    pt.temp = static_cast<int>(std::lround(val->valuedouble));
                }
                if (si) {
                    if (cJSON *sv = cJSON_GetObjectItemCaseSensitive(si, "value"); cJSON_IsString(sv)) {
                        pt.skycon = sv->valuestring;
                    }
                }
                next.hourly.push_back(std::move(pt));
            }
        }
    }

    /* ---- Daily (3-5 days + 4 life indices) ---- */
    if (cJSON *dl = cJSON_GetObjectItemCaseSensitive(jres, "daily"); cJSON_IsObject(dl)) {
        cJSON *temps = cJSON_GetObjectItemCaseSensitive(dl, "temperature");
        cJSON *skys = cJSON_GetObjectItemCaseSensitive(dl, "skycon");
        if (cJSON_IsArray(temps)) {
            const int n = std::min(5, cJSON_GetArraySize(temps));
            next.daily.reserve(static_cast<size_t>(n));
            for (int i = 0; i < n; ++i) {
                cJSON *ti = cJSON_GetArrayItem(temps, i);
                cJSON *si = cJSON_IsArray(skys) ? cJSON_GetArrayItem(skys, i) : nullptr;
                DailyPoint dp{};
                std::string dstr;
                if (cJSON *dt = cJSON_GetObjectItemCaseSensitive(ti, "date"); cJSON_IsString(dt)) {
                    dstr = dt->valuestring;
                }
                dp.date_label = format_day_label(dstr, i);
                if (cJSON *mn = cJSON_GetObjectItemCaseSensitive(ti, "min"); cJSON_IsNumber(mn)) {
                    dp.min_temp = static_cast<int>(std::lround(mn->valuedouble));
                }
                if (cJSON *mx = cJSON_GetObjectItemCaseSensitive(ti, "max"); cJSON_IsNumber(mx)) {
                    dp.max_temp = static_cast<int>(std::lround(mx->valuedouble));
                }
                if (si) {
                    if (cJSON *sv = cJSON_GetObjectItemCaseSensitive(si, "value"); cJSON_IsString(sv)) {
                        dp.skycon = sv->valuestring;
                    }
                }
                if (i == 0) {
                    next.min_temp = dp.min_temp;
                    next.max_temp = dp.max_temp;
                }
                next.daily.push_back(std::move(dp));
            }
        }
        auto read_life = [&](cJSON *li, const char *key) -> LifeIndexItem {
            LifeIndexItem out{};
            cJSON *arr = cJSON_GetObjectItemCaseSensitive(li, key);
            if (cJSON_IsArray(arr) && cJSON_GetArraySize(arr) > 0) {
                cJSON *it0 = cJSON_GetArrayItem(arr, 0);
                if (cJSON *ix = cJSON_GetObjectItemCaseSensitive(it0, "index"); cJSON_IsString(ix)) {
                    out.index = ix->valuestring;
                }
                if (cJSON *ds = cJSON_GetObjectItemCaseSensitive(it0, "desc"); cJSON_IsString(ds)) {
                    out.desc = ds->valuestring;
                }
            }
            return out;
        };
        if (cJSON *li = cJSON_GetObjectItemCaseSensitive(dl, "life_index"); cJSON_IsObject(li)) {
            next.dressing = read_life(li, "dressing");
            next.comfort = read_life(li, "comfort");
            next.cold_risk = read_life(li, "coldRisk");
            next.car_washing = read_life(li, "carWashing");
        }
    }

    cJSON_Delete(root);

    {
        std::lock_guard<std::mutex> lock(s_mu);
        const auto found = std::find_if(s_cities.begin(), s_cities.end(), [&](const CityEntry &c) {
            return c.name == target.name && c.lon == target.lon && c.lat == target.lat;
        });
        if (found == s_cities.end()) return true;
        city_idx = static_cast<int>(found - s_cities.begin());
        next.active_city_index = city_idx;
        {
            s_cities[city_idx].has_cache = true;
            s_cities[city_idx].cached_temp = next.temp;
            s_cities[city_idx].cached_min = next.min_temp;
            s_cities[city_idx].cached_max = next.max_temp;
            s_cities[city_idx].cached_skycon = next.skycon;
        }
        if (city_idx == s_active_idx) {
            s_snap = next;
        }
    }

    ESP_LOGI(TAG, "Caiyun updated [%s]: %dC %s (%d~%dC), AQI=%d(%s), %u hourly, %u daily",
             next.city_name.c_str(), next.temp, next.skycon_cn.c_str(),
             next.min_temp, next.max_temp, next.aqi_chn, next.aqi_desc.c_str(),
             static_cast<unsigned>(next.hourly.size()), static_cast<unsigned>(next.daily.size()));
    return true;
}

} // namespace watch_weather
