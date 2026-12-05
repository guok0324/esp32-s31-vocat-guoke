#include "modules/web/web_console.hpp"
#include "modules/web/web_console_html.hpp"

#include <algorithm>
#include <atomic>
#include <cctype>
#include <charconv>
#include <climits>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <dirent.h>
#include <fcntl.h>
#include <mutex>
#include <string>
#include <string_view>
#include <strings.h>
#include <sys/stat.h>
#include <unistd.h>
#include <vector>

#include "cJSON.h"
#include "esp_heap_caps.h"
#include "esp_http_server.h"
#include "esp_log.h"
#include "esp_private/esp_cache_private.h"
#include "esp_netif.h"
#include "esp_random.h"
#include "esp_system.h"
#include "esp_timer.h"
#include "esp_wifi.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "lwip/sockets.h"

#include "brookesia/service_helper.hpp"
#include "modules/camera_capture.hpp"
#include "modules/config/watch_config.hpp"
#include "modules/alarm/alarm_manager.hpp"
#include "modules/weather/weather_service.hpp"
#include "modules/display/display.hpp"
#include "modules/display/ui/ui_theme.hpp"
#include "modules/general_services.hpp"
#include "modules/cloud/cloud_client.hpp"
#include "modules/cloud/intercom.hpp"
#include "modules/media/music_session.hpp"
#include "modules/media/music_downloader.hpp"
#include "modules/power/battery.hpp"
#include "modules/storage/storage_manager.hpp"

namespace web {
namespace {

using namespace esp_brookesia;
using AudioPlaybackHelper = service::helper::AudioPlayback;
using DisplayHelper = service::helper::Display;

constexpr const char *TAG = "WebConsole";
constexpr uint16_t kControlPort = 80;
constexpr uint16_t kStreamPort = 81;
constexpr size_t kChunkBytes = 4096;
constexpr size_t kUploadChunkBytes = 64 * 1024;
constexpr size_t kMaxJsonBodyBytes = 4096;
constexpr size_t kMaxListEntries = 128;
constexpr uint64_t kUploadFreeMarginBytes = 4ULL * 1024ULL * 1024ULL; // 4 MB safety reserve

std::mutex s_srv_mu;
httpd_handle_t s_ctrl_srv = nullptr;
httpd_handle_t s_stream_srv = nullptr;
std::atomic<bool> s_stream_active{false};
std::atomic<bool> s_stream_abort{false};
std::atomic<int> s_stream_fps_x10{0};
std::atomic<int> s_cached_brightness{80};

constexpr int kSessionSeconds = 15 * 60;
std::mutex s_lan_mu;
std::string s_pair_code;
std::string s_session_token;
int64_t s_pair_expires_us = 0;
int64_t s_session_expires_us = 0;
int64_t s_last_pair_prompt_us = -5000000;
unsigned s_pair_attempts = 0;

std::string header(httpd_req_t *req, const char *name, size_t maximum)
{
    const size_t len = httpd_req_get_hdr_value_len(req, name);
    if (!len || len > maximum) return {};
    std::string value(len + 1, '\0');
    if (httpd_req_get_hdr_value_str(req, name, value.data(), value.size()) != ESP_OK) return {};
    value.resize(len);
    return value;
}

bool valid_host(httpd_req_t *req, bool stream = false)
{
    const auto ip = WebConsole::current_ip();
    const auto host = header(req, "Host", 32);
    if (ip.empty()) return false;
    if (stream) return host == ip + ":81";
    return host == ip || host == ip + ":80";
}

bool same_origin(httpd_req_t *req)
{
    return httpd_req_get_hdr_value_len(req, "Origin") == 0 ||
           header(req, "Origin", 72) == "http://" + header(req, "Host", 32);
}

bool session_matches(const std::string &cookies)
{
    std::lock_guard<std::mutex> lock(s_lan_mu);
    if (s_session_token.empty() || esp_timer_get_time() >= s_session_expires_us) return false;
    const std::string expected = "vocat_lan=" + s_session_token;
    size_t start = 0;
    while (start < cookies.size()) {
        while (start < cookies.size() && cookies[start] == ' ') ++start;
        const size_t end = cookies.find(';', start);
        if (cookies.substr(start, end == std::string::npos ? end : end - start) == expected) return true;
        if (end == std::string::npos) break;
        start = end + 1;
    }
    return false;
}

int hex_val(char c)
{
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return 10 + (c - 'a');
    if (c >= 'A' && c <= 'F') return 10 + (c - 'A');
    return -1;
}

std::string url_decode(const std::string &in)
{
    std::string out;
    out.reserve(in.size());
    for (size_t i = 0; i < in.size(); ++i) {
        if (in[i] == '%' && i + 2 < in.size()) {
            const int hi = hex_val(in[i + 1]);
            const int lo = hex_val(in[i + 2]);
            if (hi >= 0 && lo >= 0) {
                out.push_back(static_cast<char>((hi << 4) | lo));
                i += 2;
                continue;
            }
        } else if (in[i] == '+') {
            out.push_back(' ');
            continue;
        }
        out.push_back(in[i]);
    }
    return out;
}

bool get_query_param(httpd_req_t *req, const char *key, std::string &out)
{
    out.clear();
    const size_t qlen = httpd_req_get_url_query_len(req);
    if (qlen == 0 || qlen > 512) {
        return false;
    }
    std::string qs(qlen + 1, '\0');
    if (httpd_req_get_url_query_str(req, qs.data(), qs.size()) != ESP_OK) {
        return false;
    }
    std::string val(qlen + 1, '\0');
    if (httpd_query_key_value(qs.c_str(), key, val.data(), val.size()) != ESP_OK) {
        return false;
    }
    val.resize(std::strlen(val.c_str()));
    out = url_decode(val);
    return true;
}

bool read_json_body(httpd_req_t *req, cJSON **out_root, std::string &err)
{
    *out_root = nullptr;
    if (req->content_len <= 0 || req->content_len > kMaxJsonBodyBytes) {
        err = "Invalid JSON body size";
        return false;
    }
    std::string body(req->content_len, '\0');
    size_t received = 0;
    while (received < static_cast<size_t>(req->content_len)) {
        const int r = httpd_req_recv(req, body.data() + received, req->content_len - received);
        if (r <= 0) {
            err = r == HTTPD_SOCK_ERR_TIMEOUT ? "Request body timed out" : "Failed to receive body";
            return false;
        }
        received += static_cast<size_t>(r);
    }
    cJSON *root = cJSON_ParseWithOpts(body.c_str(), nullptr, true);
    if (root == nullptr || !cJSON_IsObject(root)) {
        if (root) cJSON_Delete(root);
        err = "Malformed JSON";
        return false;
    }
    *out_root = root;
    return true;
}

esp_err_t send_json(httpd_req_t *req, cJSON *obj, const char *status = "200 OK")
{
    char *txt = cJSON_PrintUnformatted(obj);
    cJSON_Delete(obj);
    if (txt == nullptr) {
        httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "JSON OOM");
        return ESP_FAIL;
    }
    httpd_resp_set_status(req, status);
    httpd_resp_set_type(req, "application/json; charset=utf-8");
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");
    const esp_err_t ret = httpd_resp_send(req, txt, std::strlen(txt));
    cJSON_free(txt);
    return ret;
}

esp_err_t send_error_json(httpd_req_t *req, const char *status, const std::string &msg)
{
    cJSON *root = cJSON_CreateObject();
    cJSON_AddBoolToObject(root, "ok", false);
    cJSON_AddStringToObject(root, "error", msg.c_str());
    return send_json(req, root, status);
}

using storage::normalize_user_sd_path;

bool is_valid_filename(const std::string &name)
{
    if (name.empty() || name.size() > 96 || name[0] == '.') {
        return false;
    }
    std::string path;
    if (!normalize_user_sd_path("/sdcard/" + name, path)) return false;
    for (unsigned char c : name) {
        if (c < 0x20 || c == '/' || c == '\\' || c == ':' || c == '*' ||
            c == '?' || c == '"' || c == '<' || c == '>' || c == '|' || c == 0x7F) {
            return false;
        }
    }
    return true;
}

bool has_audio_ext(const std::string &name)
{
    static const char *const kExts[] = {".mp3", ".wav", ".aac", ".flac", ".ogg", ".m4a"};
    for (const char *ext : kExts) {
        const size_t el = std::strlen(ext);
        if (name.size() > el && strcasecmp(name.c_str() + name.size() - el, ext) == 0) {
            return true;
        }
    }
    return false;
}

const char *mime_for_path(const std::string &path)
{
    auto ends = [&](const char *ext) {
        const size_t el = std::strlen(ext);
        return path.size() > el && strcasecmp(path.c_str() + path.size() - el, ext) == 0;
    };
    if (ends(".jpg") || ends(".jpeg")) return "image/jpeg";
    if (ends(".png")) return "image/png";
    if (ends(".bmp")) return "image/bmp";
    if (ends(".webp")) return "image/webp";
    if (ends(".mp3")) return "audio/mpeg";
    if (ends(".wav")) return "audio/wav";
    if (ends(".flac")) return "audio/flac";
    if (ends(".aac")) return "audio/aac";
    if (ends(".ogg")) return "audio/ogg";
    if (ends(".m4a")) return "audio/mp4";
    if (ends(".mp4")) return "video/mp4";
    if (ends(".webm")) return "video/webm";
    if (ends(".mjpg") || ends(".mjpeg")) return "video/x-motion-jpeg";
    if (ends(".json")) return "application/json; charset=utf-8";
    if (ends(".txt") || ends(".log") || ends(".md")) return "text/plain; charset=utf-8";
    return "application/octet-stream";
}

/* ==================== Port 80 Handlers ==================== */

esp_err_t handle_index(httpd_req_t *req)
{
    if (!valid_host(req)) return send_error_json(req, "403 Forbidden", "Use the watch IP address");
    static constexpr const char *pair_page = R"html(<!doctype html><html lang="zh-CN"><meta charset="utf-8">
<meta name="viewport" content="width=device-width,initial-scale=1"><title>喵伴局域网管理</title>
<style>*{box-sizing:border-box}body{font:16px/1.6 system-ui;background:#edf3f7;color:#142e41;margin:8vh auto;padding:16px;max-width:480px}
main{background:#fff;border:1px solid #d4e1eb;border-radius:16px;padding:clamp(16px,5vw,30px)}h1{margin-top:0}
label{display:block;font-weight:650}input,button{font:inherit;padding:.55em .8em;margin:.35em .3em .2em 0;border-radius:8px;border:1px solid #a9bdcc}
input{width:100%;letter-spacing:.15em}button{background:#146495;color:#fff;cursor:pointer}button+button{background:#f0f6fa;color:#142e41}
:focus-visible{outline:2px solid #146495;outline-offset:3px}[role=status]{color:#4f6678}</style>
<main><h1>连接喵伴</h1><p>输入桌宠显示的配对码。也可以在桌宠的「设置 → 局域网管理」里查看。</p>
<form><label for="pairCode">六位配对码</label><input id="pairCode" name="code" inputmode="numeric" pattern="[0-9]{6}" maxlength="6" autocomplete="one-time-code" required>
<button>连接</button><button type="button" id="showCode">在桌宠上显示</button><p role="status"></p></form></main>
<script>const f=document.querySelector('form'),st=f.querySelector('[role=status]');
async function showCode(){try{const r=await fetch('/api/local/pairing-prompt',{method:'POST',mode:'same-origin'});
st.textContent=r.ok?'请查看桌宠屏幕。':'请在桌宠设置中打开局域网管理，或稍后重试。'}
catch{st.textContent='请求未送达，请重试。'}}
document.getElementById('showCode').onclick=showCode;
if(window.top===window&&document.visibilityState==='visible')showCode();
f.onsubmit=async e=>{e.preventDefault();try{const r=await fetch('/api/local/session',{method:'POST',
headers:{'Content-Type':'application/json'},body:JSON.stringify({code:f.elements.code.value})});
if(r.ok){location.reload();return}st.textContent='配对失败，请在手表重新获取配对码。'}
catch{st.textContent='连接中断，请重试。'}};</script></html>)html";
    httpd_resp_set_type(req, "text/html; charset=utf-8");
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");
    httpd_resp_set_hdr(req, "X-Frame-Options", "DENY");
    const bool authorized = session_matches(header(req, "Cookie", 512));
    return httpd_resp_send(req, authorized ? kWebConsoleHtml : pair_page, HTTPD_RESP_USE_STRLEN);
}

esp_err_t handle_pairing_prompt(httpd_req_t *req)
{
    if (!valid_host(req) || header(req, "Origin", 72) != "http://" + header(req, "Host", 32)) {
        return send_error_json(req, "403 Forbidden", "Invalid origin");
    }
    bool throttled;
    {
        std::lock_guard lock(s_lan_mu);
        const auto now = esp_timer_get_time();
        throttled = now - s_last_pair_prompt_us < 5000000;
        if (!throttled) s_last_pair_prompt_us = now;
    }
    if (!throttled && !Display::get_instance().request_lan_pairing_prompt()) {
        return send_error_json(req, "503 Service Unavailable", "请在桌宠设置中查看配对码");
    }
    httpd_resp_set_status(req, "202 Accepted");
    return httpd_resp_send(req, nullptr, 0);
}

esp_err_t handle_pair(httpd_req_t *req)
{
    if (!valid_host(req) || !same_origin(req)) {
        return send_error_json(req, "403 Forbidden", "Invalid origin");
    }
    cJSON *body = nullptr;
    std::string error;
    if (!read_json_body(req, &body, error)) return send_error_json(req, "400 Bad Request", error);
    const char *value = cJSON_GetStringValue(cJSON_GetObjectItemCaseSensitive(body, "code"));
    const std::string code = value ? value : "";
    cJSON_Delete(body);

    std::string cookie;
    {
        std::unique_lock<std::mutex> lock(s_lan_mu);
        const int64_t now = esp_timer_get_time();
        if (s_pair_code.empty() || now >= s_pair_expires_us || s_pair_attempts >= 5 || code != s_pair_code) {
            if (++s_pair_attempts >= 5) s_pair_code.clear();
            lock.unlock();
            return send_error_json(req, "401 Unauthorized", "Pairing code expired or invalid");
        }
        s_pair_code.clear();
        uint8_t nonce[16]{};
        esp_fill_random(nonce, sizeof(nonce));
        char token[33]{};
        for (size_t i = 0; i < sizeof(nonce); ++i) {
            snprintf(token + i * 2, 3, "%02x", static_cast<unsigned>(nonce[i]));
        }
        s_session_token = token;
        s_session_expires_us = now + static_cast<int64_t>(kSessionSeconds) * 1000000;
        cookie = "vocat_lan=" + s_session_token + "; Path=/; HttpOnly; SameSite=Strict; Max-Age=" +
                 std::to_string(kSessionSeconds);
    }
    httpd_resp_set_hdr(req, "Set-Cookie", cookie.c_str());
    cJSON *result = cJSON_CreateObject();
    cJSON_AddBoolToObject(result, "ok", true);
    return send_json(req, result);
}

esp_err_t require_session(httpd_req_t *req)
{
    if (!valid_host(req) || (req->method == HTTP_POST && !same_origin(req))) {
        return send_error_json(req, "403 Forbidden", "Invalid origin");
    }
    if (!session_matches(header(req, "Cookie", 512))) {
        return send_error_json(req, "401 Unauthorized", "Pairing required");
    }
    const auto *route = static_cast<const httpd_uri_t *>(req->user_ctx);
    return route->handler(req);
}

esp_err_t handle_status(httpd_req_t *req)
{
    cJSON *root = cJSON_CreateObject();
    cJSON_AddBoolToObject(root, "ok", true);
    cJSON_AddStringToObject(root, "ip", WebConsole::current_ip().c_str());
    cJSON_AddStringToObject(root, "wifi_phy", WebConsole::negotiated_phy_mode().c_str());

    wifi_ap_record_t ap{};
    if (esp_wifi_sta_get_ap_info(&ap) == ESP_OK) {
        char ssid[33] = {};
        std::memcpy(ssid, ap.ssid, 32);
        cJSON_AddStringToObject(root, "ssid", ssid);
        cJSON_AddNumberToObject(root, "rssi", ap.rssi);
    } else {
        cJSON_AddStringToObject(root, "ssid", "");
        cJSON_AddNumberToObject(root, "rssi", 0);
    }

    const auto batt = battery::get();
    cJSON *jb = cJSON_CreateObject();
    cJSON_AddBoolToObject(jb, "valid", batt.valid);
    cJSON_AddBoolToObject(jb, "charging", batt.charging);
    cJSON_AddNumberToObject(jb, "percent", batt.percent);
    cJSON_AddNumberToObject(jb, "voltage_mv", batt.voltage_mv);
    cJSON_AddNumberToObject(jb, "current_ma", batt.current_ma);
    cJSON_AddItemToObject(root, "battery", jb);

    const bool sd_ok = storage::sd_ready();
    cJSON *jsd = cJSON_CreateObject();
    cJSON_AddBoolToObject(jsd, "mounted", sd_ok);
    cJSON_AddNumberToObject(jsd, "free_mb", sd_ok ? (static_cast<double>(storage::free_kb()) / 1024.0) : 0.0);
    cJSON_AddNumberToObject(jsd, "total_mb", sd_ok ? (static_cast<double>(storage::total_kb()) / 1024.0) : 0.0);
    cJSON_AddItemToObject(root, "sd", jsd);

    cJSON_AddNumberToObject(root, "psram_free_kb", heap_caps_get_free_size(MALLOC_CAP_SPIRAM) / 1024);
    cJSON_AddNumberToObject(root, "psram_total_kb", heap_caps_get_total_size(MALLOC_CAP_SPIRAM) / 1024);
    multi_heap_info_t sram{};
    heap_caps_get_info(&sram, MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
    cJSON_AddNumberToObject(root, "sram_free_kb", sram.total_free_bytes / 1024);
    cJSON_AddNumberToObject(root, "sram_free_bytes", sram.total_free_bytes);
    cJSON_AddNumberToObject(root, "sram_largest_free_bytes", sram.largest_free_block);
    cJSON_AddNumberToObject(root, "sram_min_free_bytes", sram.minimum_free_bytes);
    cJSON_AddNumberToObject(root, "uptime_s", static_cast<double>(esp_timer_get_time() / 1000000LL));
    cJSON_AddStringToObject(root, "screen", Display::get_instance().current_screen_name().c_str());
    cJSON_AddNumberToObject(root, "volume", GeneralServices::get_instance().user_volume(70));
    cJSON_AddBoolToObject(root, "muted", GeneralServices::get_instance().is_muted());
    cJSON_AddNumberToObject(root, "brightness", s_cached_brightness.load());
    cJSON_AddNumberToObject(root, "alarm_count", static_cast<double>(watch_alarm::AlarmManager::get_instance().list_alarms().size()));
    cJSON_AddBoolToObject(root, "alarm_ringing", watch_alarm::AlarmManager::get_instance().is_ringing());
    cJSON_AddNumberToObject(root, "notify_count", static_cast<double>(watch_alarm::AlarmManager::get_instance().list_notifications().size()));
    {
        const auto ws = watch_weather::WeatherService::get_instance().snapshot();
        cJSON *jw = cJSON_CreateObject();
        cJSON_AddBoolToObject(jw, "valid", ws.valid);
        cJSON_AddStringToObject(jw, "city", ws.city_name.c_str());
        cJSON_AddNumberToObject(jw, "temp", ws.temp);
        cJSON_AddNumberToObject(jw, "min", ws.min_temp);
        cJSON_AddNumberToObject(jw, "max", ws.max_temp);
        cJSON_AddStringToObject(jw, "skycon_cn", ws.skycon_cn.c_str());
        cJSON_AddNumberToObject(jw, "aqi", ws.aqi_chn);
        cJSON_AddStringToObject(jw, "aqi_desc", ws.aqi_desc.c_str());
        cJSON_AddItemToObject(root, "weather", jw);
    }
    cJSON_AddNumberToObject(root, "camera_leases", camera_capture::active_leases());
    cJSON_AddBoolToObject(root, "stream_active", s_stream_active.load());
    cJSON_AddNumberToObject(root, "stream_fps", static_cast<double>(s_stream_fps_x10.load()) / 10.0);
    cJSON_AddBoolToObject(root, "web_stream_enabled", watch_config::get().web_stream_enabled);
    cJSON_AddNumberToObject(root, "ui_theme", watch_config::get().ui_theme);

    return send_json(req, root);
}

esp_err_t handle_get_config(httpd_req_t *req)
{
    const auto cfg = watch_config::get();
    cJSON *root = cJSON_CreateObject();
    cJSON_AddBoolToObject(root, "ok", true);
    cJSON_AddStringToObject(root, "music_api_url", cfg.music_api_url.c_str());
    cJSON_AddStringToObject(root, "music_platform", cfg.music_platform.c_str());
    cJSON_AddBoolToObject(root, "has_music_api_key", watch_config::has_music_api_key());
    cJSON_AddBoolToObject(root, "custom_music_api_key", watch_config::has_custom_music_api_key());
    cJSON_AddBoolToObject(root, "has_caiyun_token", watch_config::has_caiyun_token());
    cJSON_AddBoolToObject(root, "custom_caiyun_token", watch_config::has_custom_caiyun_token());
    cJSON_AddNumberToObject(root, "cam_quality", cfg.cam_quality);
    cJSON_AddNumberToObject(root, "cam_stream_fps", cfg.cam_stream_fps);
    cJSON_AddNumberToObject(root, "cam_orientation", cfg.cam_orientation);
    cJSON_AddBoolToObject(root, "cam_fullscreen", cfg.cam_fullscreen);
    cJSON_AddBoolToObject(root, "web_stream_enabled", cfg.web_stream_enabled);
    cJSON_AddNumberToObject(root, "ui_theme", cfg.ui_theme);
    return send_json(req, root);
}

esp_err_t handle_post_config(httpd_req_t *req)
{
    cJSON *body = nullptr;
    std::string err;
    if (!read_json_body(req, &body, err)) {
        return send_error_json(req, "400 Bad Request", err);
    }

    bool abort_stream = false;
    bool theme_changed = false;
    bool caiyun_updated = false;
    int new_theme = 0;
    const bool saved = watch_config::update_and_save([&](watch_config::Config &c) {
        if (cJSON *v = cJSON_GetObjectItemCaseSensitive(body, "ui_theme"); cJSON_IsNumber(v)) {
            int idx = v->valueint;
            if (idx < 0) idx = 0;
            if (idx > 2) idx = 2;
            c.ui_theme = idx;
            new_theme = idx;
            theme_changed = true;
        }
        if (cJSON *v = cJSON_GetObjectItemCaseSensitive(body, "music_api_url"); cJSON_IsString(v) && v->valuestring[0]) {
            c.music_api_url = v->valuestring;
        }
        if (cJSON *v = cJSON_GetObjectItemCaseSensitive(body, "music_platform"); cJSON_IsString(v) && v->valuestring[0]) {
            c.music_platform = v->valuestring;
        }
        if (cJSON *v = cJSON_GetObjectItemCaseSensitive(body, "clear_music_api_key"); cJSON_IsTrue(v)) {
            c.music_api_key.clear();
        } else if (cJSON *v = cJSON_GetObjectItemCaseSensitive(body, "music_api_key"); cJSON_IsString(v) && v->valuestring[0]) {
            c.music_api_key = v->valuestring;
        }
        if (cJSON *v = cJSON_GetObjectItemCaseSensitive(body, "clear_caiyun_token"); cJSON_IsTrue(v)) {
            c.caiyun_api_token.clear();
            caiyun_updated = true;
        } else if (cJSON *v = cJSON_GetObjectItemCaseSensitive(body, "caiyun_token"); cJSON_IsString(v) && v->valuestring[0]) {
            c.caiyun_api_token = v->valuestring;
            caiyun_updated = true;
        }
        if (cJSON *v = cJSON_GetObjectItemCaseSensitive(body, "cam_quality"); cJSON_IsNumber(v)) {
            c.cam_quality = v->valueint;
        }
        if (cJSON *v = cJSON_GetObjectItemCaseSensitive(body, "cam_stream_fps"); cJSON_IsNumber(v)) {
            c.cam_stream_fps = v->valueint;
        }
        if (cJSON *v = cJSON_GetObjectItemCaseSensitive(body, "cam_orientation"); cJSON_IsNumber(v)) {
            c.cam_orientation = v->valueint;
        }
        if (cJSON *v = cJSON_GetObjectItemCaseSensitive(body, "cam_fullscreen"); cJSON_IsBool(v)) {
            c.cam_fullscreen = cJSON_IsTrue(v);
        }
        if (cJSON *v = cJSON_GetObjectItemCaseSensitive(body, "web_stream_enabled"); cJSON_IsBool(v)) {
            c.web_stream_enabled = cJSON_IsTrue(v);
            if (!c.web_stream_enabled) abort_stream = true;
        }
    });
    cJSON_Delete(body);

    if (saved && abort_stream) {
        s_stream_abort.store(true, std::memory_order_release);
    }
    if (saved && theme_changed) {
        watch_ui::set_theme(new_theme, false);
    }
    if (saved && caiyun_updated) {
        watch_weather::WeatherService::get_instance().request_refresh(true);
    }

    cJSON *resp = cJSON_CreateObject();
    cJSON_AddBoolToObject(resp, "ok", saved);
    if (!saved) {
        cJSON_AddStringToObject(resp, "error", "NVS persistence failed");
        return send_json(req, resp, "500 Internal Server Error");
    }
    return send_json(req, resp);
}

esp_err_t handle_control(httpd_req_t *req)
{
    cJSON *body = nullptr;
    std::string err;
    if (!read_json_body(req, &body, err)) {
        return send_error_json(req, "400 Bad Request", err);
    }
    cJSON *ja = cJSON_GetObjectItemCaseSensitive(body, "action");
    if (!cJSON_IsString(ja) || !ja->valuestring[0]) {
        cJSON_Delete(body);
        return send_error_json(req, "400 Bad Request", "Missing action");
    }
    const std::string action = ja->valuestring;
    std::string msg = "OK";
    bool ok = true;

    if ((action == "reboot" && (watch_intercom::busy() || watch_cloud::CloudClient::get_instance().viewing())) ||
        (action == "open_app" && watch_intercom::foreground_call())) {
        cJSON_Delete(body);
        return send_error_json(req, "409 Conflict", "请先结束远程查看或通话");
    }
    if (action == "open_app") {
        cJSON *japp = cJSON_GetObjectItemCaseSensitive(body, "app");
        const std::string app = (cJSON_IsString(japp) && japp->valuestring) ? japp->valuestring : "";
        std::string active_app;
        ok = Display::get_instance().open_app(app, active_app, err, false);
        msg = ok ? ("已切换至 " + active_app) : err;
    } else if (action == "set_volume") {
        cJSON *jv = cJSON_GetObjectItemCaseSensitive(body, "value");
        const int vol = cJSON_IsNumber(jv) ? std::clamp(jv->valueint, 0, 100) : 70;
        GeneralServices::get_instance().set_user_volume(vol);
        if (AudioPlaybackHelper::is_available()) {
            AudioPlaybackHelper::call_function_async(AudioPlaybackHelper::FunctionId::SetVolume, static_cast<double>(vol));
        }
        msg = (vol == 0) ? "已静音 (0%)" : ("音量已设为 " + std::to_string(vol) + "%");
    } else if (action == "toggle_mute") {
        GeneralServices::get_instance().toggle_mute();
        msg = GeneralServices::get_instance().is_muted() ? "已开启静音" : "已取消静音";
    } else if (action == "set_mute") {
        cJSON *jm = cJSON_GetObjectItemCaseSensitive(body, "muted");
        const bool m = cJSON_IsTrue(jm);
        GeneralServices::get_instance().set_muted(m);
        msg = m ? "已开启静音" : "已取消静音";
    } else if (action == "set_brightness") {
        cJSON *jv = cJSON_GetObjectItemCaseSensitive(body, "value");
        const int bri = cJSON_IsNumber(jv) ? std::clamp(jv->valueint, 10, 100) : 80;
        s_cached_brightness.store(bri);
        if (DisplayHelper::is_available()) {
            DisplayHelper::call_function_async(
                DisplayHelper::FunctionId::SetBacklightBrightness,
                static_cast<double>(Display::get_instance().output_id()),
                static_cast<double>(bri));
        }
        msg = "亮度已设为 " + std::to_string(bri) + "%";
    } else if (action == "camera_stream_enable") {
        cJSON *je = cJSON_GetObjectItemCaseSensitive(body, "enabled");
        const bool en = cJSON_IsTrue(je);
        ok = WebConsole::get_instance().set_stream_enabled(en);
        msg = en ? "已允许局域网相机共享" : "已关闭局域网相机共享";
    } else if (action == "camera_save_photo") {
        storage::mount();
        storage::SdAccess sd;
        if (!sd) {
            ok = false;
            err = "SD卡未挂载";
        } else if (!camera_capture::acquire(camera_capture::Lease::Snapshot)) {
            ok = false;
            err = "摄像头启动失败";
        } else {
            std::vector<uint8_t> jpg;
            const int q = watch_config::get().cam_quality;
            const bool got = camera_capture::capture_jpeg_frame(jpg, std::max(q, 80), true);
            camera_capture::release(camera_capture::Lease::Snapshot);
            if (!got || jpg.empty()) {
                ok = false;
                err = "拍照编码失败";
            } else {
                std::string path;
                ok = storage::save_photo(jpg.data(), jpg.size(), path);
                if (ok) msg = "已保存 " + path;
                else err = "保存照片失败";
            }
        }
    } else if (action == "reboot") {
        msg = "手表将在 500ms 后重启";
        auto sched = GeneralServices::get_instance().task_scheduler();
        if (sched) {
            sched->post_delayed([]() { esp_restart(); }, 500);
        } else {
            esp_restart();
        }
    } else {
        ok = false;
        err = "未知控制动作: " + action;
    }

    cJSON_Delete(body);
    if (!ok) {
        return send_error_json(req, "400 Bad Request", err.empty() ? msg : err);
    }
    cJSON *resp = cJSON_CreateObject();
    cJSON_AddBoolToObject(resp, "ok", true);
    cJSON_AddStringToObject(resp, "message", msg.c_str());
    return send_json(req, resp);
}

esp_err_t handle_camera_snapshot(httpd_req_t *req)
{
    if (!watch_config::get().web_stream_enabled) {
        return send_error_json(req, "403 Forbidden", "局域网相机共享已关闭");
    }
    std::string hd_str;
    const bool hd = get_query_param(req, "hd", hd_str) && (hd_str == "1" || hd_str == "true");

    if (!camera_capture::acquire(camera_capture::Lease::Snapshot)) {
        return send_error_json(req, "503 Service Unavailable", "摄像头启动失败");
    }
    std::vector<uint8_t> jpg;
    const int q = watch_config::get().cam_quality;
    const bool ok = camera_capture::capture_jpeg_frame(jpg, q, hd);
    camera_capture::release(camera_capture::Lease::Snapshot);

    if (!ok || jpg.empty()) {
        return send_error_json(req, "500 Internal Server Error", "抓拍失败");
    }
    httpd_resp_set_type(req, "image/jpeg");
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");
    return httpd_resp_send(req, reinterpret_cast<const char *>(jpg.data()), jpg.size());
}

esp_err_t handle_music_status(httpd_req_t *req)
{
    auto &ms = media::MusicSession::get_instance();
    const auto st = ms.snapshot(true);
    cJSON *root = cJSON_CreateObject();
    cJSON_AddBoolToObject(root, "ok", true);
    cJSON_AddStringToObject(root, "source", media::music_source_name(st.source));
    cJSON_AddStringToObject(root, "status", media::play_status_name(st.state));
    cJSON_AddStringToObject(root, "title", st.title.c_str());
    cJSON_AddStringToObject(root, "artist", st.artist.c_str());
    cJSON_AddStringToObject(root, "track_id", st.track_id.c_str());
    cJSON_AddNumberToObject(root, "elapsed_ms", st.elapsed_ms);
    cJSON_AddNumberToObject(root, "duration_ms", st.duration_ms);
    cJSON_AddBoolToObject(root, "http_active", st.buffering || st.buffer_capacity > 0);
    cJSON_AddNumberToObject(root, "http_filled", st.buffer_bytes);
    cJSON_AddNumberToObject(root, "http_cap", st.buffer_capacity);
    cJSON_AddNumberToObject(root, "http_kbps", st.buffer_speed_kbps);
    auto locals = ms.cached_local_tracks();
    if (locals.empty()) {
        locals = ms.scan_local_tracks();
    }
    int sd_count = 0;
    for (const auto &t : locals) {
        if (t.url.starts_with("file://sdcard/")) sd_count++;
    }
    cJSON_AddNumberToObject(root, "local_count", sd_count);
    return send_json(req, root);
}

esp_err_t handle_music_tracks(httpd_req_t *req)
{
    std::string refresh;
    const bool force_scan = get_query_param(req, "refresh", refresh) && (refresh == "1" || refresh == "true");
    auto &ms = media::MusicSession::get_instance();
    auto tracks = force_scan ? ms.scan_local_tracks() : ms.cached_local_tracks();
    if (tracks.empty()) {
        tracks = ms.scan_local_tracks();
    }
    cJSON *root = cJSON_CreateObject();
    cJSON_AddBoolToObject(root, "ok", true);
    cJSON *sd_arr = cJSON_AddArrayToObject(root, "sd_tracks");
    cJSON *bi_arr = cJSON_AddArrayToObject(root, "builtin_tracks");
    for (const auto &t : tracks) {
        cJSON *it = cJSON_CreateObject();
        cJSON_AddStringToObject(it, "track_id", t.track_id.c_str());
        cJSON_AddStringToObject(it, "title", t.title.c_str());
        cJSON_AddStringToObject(it, "artist", t.artist.c_str());
        cJSON_AddStringToObject(it, "source_label", t.source_label.c_str());
        cJSON_AddStringToObject(it, "url", t.url.c_str());
        if (t.url.starts_with("file://sdcard/")) {
            cJSON_AddItemToArray(sd_arr, it);
        } else {
            cJSON_AddItemToArray(bi_arr, it);
        }
    }
    return send_json(req, root);
}

esp_err_t handle_notify_get(httpd_req_t *req)
{
    auto &mgr = watch_alarm::AlarmManager::get_instance();
    const auto list = mgr.list_notifications();
    cJSON *root = cJSON_CreateObject();
    cJSON_AddBoolToObject(root, "ok", true);
    cJSON *arr = cJSON_AddArrayToObject(root, "notifications");
    for (const auto &n : list) {
        cJSON *it = cJSON_CreateObject();
        cJSON_AddNumberToObject(it, "id", n.id);
        cJSON_AddStringToObject(it, "source", n.source.c_str());
        cJSON_AddStringToObject(it, "title", n.title.c_str());
        cJSON_AddStringToObject(it, "body", n.body.c_str());
        cJSON_AddNumberToObject(it, "created_ms", static_cast<double>(n.created_us / 1000LL));
        cJSON_AddItemToArray(arr, it);
    }
    return send_json(req, root);
}

esp_err_t handle_notify_post(httpd_req_t *req)
{
    cJSON *body = nullptr;
    std::string err;
    if (!read_json_body(req, &body, err)) {
        return send_error_json(req, "400 Bad Request", err);
    }
    auto &mgr = watch_alarm::AlarmManager::get_instance();
    cJSON *ja = cJSON_GetObjectItemCaseSensitive(body, "action");
    const std::string action = (cJSON_IsString(ja) && ja->valuestring) ? ja->valuestring : "push";
    if (action == "clear") {
        mgr.clear_notifications();
        cJSON_Delete(body);
        cJSON *resp = cJSON_CreateObject();
        cJSON_AddBoolToObject(resp, "ok", true);
        cJSON_AddStringToObject(resp, "message", "已清空通知");
        return send_json(req, resp);
    }
    if (action == "dismiss") {
        cJSON *jid = cJSON_GetObjectItemCaseSensitive(body, "id");
        const uint32_t id = cJSON_IsNumber(jid) ? static_cast<uint32_t>(jid->valueint) : 0;
        mgr.dismiss_notification(id);
        cJSON_Delete(body);
        cJSON *resp = cJSON_CreateObject();
        cJSON_AddBoolToObject(resp, "ok", true);
        return send_json(req, resp);
    }
    cJSON *jt = cJSON_GetObjectItemCaseSensitive(body, "title");
    cJSON *jb = cJSON_GetObjectItemCaseSensitive(body, "body");
    cJSON *js = cJSON_GetObjectItemCaseSensitive(body, "source");
    const std::string title = (cJSON_IsString(jt) && jt->valuestring) ? jt->valuestring : "局域网提醒";
    const std::string msg_body = (cJSON_IsString(jb) && jb->valuestring) ? jb->valuestring : "";
    const std::string src = (cJSON_IsString(js) && js->valuestring && js->valuestring[0]) ? js->valuestring : "Web总控";
    cJSON_Delete(body);

    const uint32_t nid = mgr.push_notification(title, msg_body, src);
    cJSON *resp = cJSON_CreateObject();
    cJSON_AddBoolToObject(resp, "ok", true);
    cJSON_AddNumberToObject(resp, "id", nid);
    cJSON_AddStringToObject(resp, "message", "通知已推送到手表");
    return send_json(req, resp);
}

esp_err_t handle_alarms_get(httpd_req_t *req)
{
    auto &mgr = watch_alarm::AlarmManager::get_instance();
    const auto list = mgr.list_alarms();
    cJSON *root = cJSON_CreateObject();
    cJSON_AddBoolToObject(root, "ok", true);
    cJSON_AddBoolToObject(root, "ringing", mgr.is_ringing());
    cJSON *arr = cJSON_AddArrayToObject(root, "alarms");
    for (const auto &a : list) {
        cJSON *it = cJSON_CreateObject();
        cJSON_AddNumberToObject(it, "id", a.id);
        cJSON_AddNumberToObject(it, "hour", a.hour);
        cJSON_AddNumberToObject(it, "minute", a.minute);
        cJSON_AddNumberToObject(it, "repeat_mask", a.repeat_mask);
        cJSON_AddStringToObject(it, "repeat_text", watch_alarm::format_repeat_mask(a.repeat_mask).c_str());
        cJSON_AddBoolToObject(it, "enabled", a.enabled);
        cJSON_AddStringToObject(it, "label", a.label.c_str());
        cJSON_AddItemToArray(arr, it);
    }
    return send_json(req, root);
}

esp_err_t handle_alarms_post(httpd_req_t *req)
{
    cJSON *body = nullptr;
    std::string err;
    if (!read_json_body(req, &body, err)) {
        return send_error_json(req, "400 Bad Request", err);
    }
    auto &mgr = watch_alarm::AlarmManager::get_instance();
    cJSON *ja = cJSON_GetObjectItemCaseSensitive(body, "action");
    const std::string action = (cJSON_IsString(ja) && ja->valuestring) ? ja->valuestring : "upsert";
    cJSON *resp = cJSON_CreateObject();

    if (action == "delete") {
        cJSON *jid = cJSON_GetObjectItemCaseSensitive(body, "id");
        const uint8_t id = cJSON_IsNumber(jid) ? static_cast<uint8_t>(jid->valueint) : 0;
        const bool ok = mgr.remove_alarm(id);
        cJSON_Delete(body);
        cJSON_AddBoolToObject(resp, "ok", ok);
        cJSON_AddStringToObject(resp, "message", ok ? "闹钟已删除" : "未找到该闹钟");
        return send_json(req, resp, ok ? "200 OK" : "404 Not Found");
    }
    if (action == "toggle") {
        cJSON *jid = cJSON_GetObjectItemCaseSensitive(body, "id");
        cJSON *je = cJSON_GetObjectItemCaseSensitive(body, "enabled");
        const uint8_t id = cJSON_IsNumber(jid) ? static_cast<uint8_t>(jid->valueint) : 0;
        const bool ok = mgr.set_enabled(id, cJSON_IsTrue(je));
        cJSON_Delete(body);
        cJSON_AddBoolToObject(resp, "ok", ok);
        return send_json(req, resp, ok ? "200 OK" : "404 Not Found");
    }
    if (action == "dismiss") {
        mgr.dismiss_ringing();
        cJSON_Delete(body);
        cJSON_AddBoolToObject(resp, "ok", true);
        return send_json(req, resp);
    }
    if (action == "snooze") {
        mgr.snooze_ringing(5);
        cJSON_Delete(body);
        cJSON_AddBoolToObject(resp, "ok", true);
        return send_json(req, resp);
    }

    watch_alarm::AlarmItem item{};
    if (cJSON *jid = cJSON_GetObjectItemCaseSensitive(body, "id"); cJSON_IsNumber(jid) && jid->valueint > 0) {
        item.id = static_cast<uint8_t>(jid->valueint);
    }
    if (cJSON *jh = cJSON_GetObjectItemCaseSensitive(body, "hour"); cJSON_IsNumber(jh)) {
        item.hour = static_cast<uint8_t>(std::clamp(jh->valueint, 0, 23));
    }
    if (cJSON *jm = cJSON_GetObjectItemCaseSensitive(body, "minute"); cJSON_IsNumber(jm)) {
        item.minute = static_cast<uint8_t>(std::clamp(jm->valueint, 0, 59));
    }
    if (cJSON *jr = cJSON_GetObjectItemCaseSensitive(body, "repeat_mask"); cJSON_IsNumber(jr)) {
        item.repeat_mask = static_cast<uint8_t>(jr->valueint & 0x7F);
    }
    if (cJSON *je = cJSON_GetObjectItemCaseSensitive(body, "enabled"); cJSON_IsBool(je)) {
        item.enabled = cJSON_IsTrue(je);
    }
    if (cJSON *jl = cJSON_GetObjectItemCaseSensitive(body, "label"); cJSON_IsString(jl) && jl->valuestring[0]) {
        item.label = jl->valuestring;
    }
    cJSON_Delete(body);

    const uint8_t saved_id = mgr.upsert_alarm(item);
    if (saved_id == 0) {
        cJSON_Delete(resp);
        return send_error_json(req, "400 Bad Request", "闹钟数量已达上限(6个)");
    }
    cJSON_AddBoolToObject(resp, "ok", true);
    cJSON_AddNumberToObject(resp, "id", saved_id);
    cJSON_AddStringToObject(resp, "message", "闹钟已保存");
    return send_json(req, resp);
}

esp_err_t handle_weather_get(httpd_req_t *req)
{
    auto &ws = watch_weather::WeatherService::get_instance();
    const auto s = ws.snapshot();
    const auto cities = ws.cities();

    cJSON *root = cJSON_CreateObject();
    cJSON_AddBoolToObject(root, "ok", true);
    cJSON_AddBoolToObject(root, "valid", s.valid);
    cJSON_AddBoolToObject(root, "fetching", s.fetching);
    cJSON_AddBoolToObject(root, "has_token", watch_config::has_caiyun_token());
    cJSON_AddStringToObject(root, "error", s.error.c_str());
    cJSON_AddNumberToObject(root, "active_city_index", s.active_city_index);
    cJSON_AddStringToObject(root, "city", s.city_name.c_str());
    cJSON_AddNumberToObject(root, "lon", s.lon);
    cJSON_AddNumberToObject(root, "lat", s.lat);
    cJSON_AddNumberToObject(root, "temp", s.temp);
    cJSON_AddNumberToObject(root, "apparent_temp", s.apparent_temp);
    cJSON_AddNumberToObject(root, "min_temp", s.min_temp);
    cJSON_AddNumberToObject(root, "max_temp", s.max_temp);
    cJSON_AddNumberToObject(root, "humidity_pct", s.humidity_pct);
    cJSON_AddStringToObject(root, "skycon", s.skycon.c_str());
    cJSON_AddStringToObject(root, "skycon_cn", s.skycon_cn.c_str());
    cJSON_AddNumberToObject(root, "aqi", s.aqi_chn);
    cJSON_AddStringToObject(root, "aqi_desc", s.aqi_desc.c_str());
    cJSON_AddNumberToObject(root, "pm25", s.pm25);
    cJSON_AddNumberToObject(root, "uv_index", s.uv_index);
    cJSON_AddStringToObject(root, "uv_desc", s.uv_desc.c_str());
    cJSON_AddStringToObject(root, "wind_dir", s.wind_dir_cn.c_str());
    cJSON_AddNumberToObject(root, "wind_level", s.wind_level);
    cJSON_AddNumberToObject(root, "wind_speed_kmh", s.wind_speed_kmh);
    cJSON_AddNumberToObject(root, "updated_age_s",
                            s.updated_us > 0 ? static_cast<double>((esp_timer_get_time() - s.updated_us) / 1000000LL) : -1);

    cJSON *life = cJSON_CreateObject();
    cJSON_AddStringToObject(life, "dressing", s.dressing.desc.c_str());
    cJSON_AddStringToObject(life, "comfort", s.comfort.desc.c_str());
    cJSON_AddStringToObject(life, "cold_risk", s.cold_risk.desc.c_str());
    cJSON_AddStringToObject(life, "car_washing", s.car_washing.desc.c_str());
    cJSON_AddItemToObject(root, "life_index", life);

    cJSON *harr = cJSON_AddArrayToObject(root, "hourly");
    for (const auto &hp : s.hourly) {
        cJSON *it = cJSON_CreateObject();
        cJSON_AddStringToObject(it, "hhmm", hp.hhmm.c_str());
        cJSON_AddNumberToObject(it, "temp", hp.temp);
        cJSON_AddStringToObject(it, "skycon", hp.skycon.c_str());
        cJSON_AddStringToObject(it, "skycon_cn", watch_weather::skycon_to_cn(hp.skycon).c_str());
        cJSON_AddItemToArray(harr, it);
    }

    cJSON *darr = cJSON_AddArrayToObject(root, "daily");
    for (const auto &dp : s.daily) {
        cJSON *it = cJSON_CreateObject();
        cJSON_AddStringToObject(it, "label", dp.date_label.c_str());
        cJSON_AddNumberToObject(it, "min", dp.min_temp);
        cJSON_AddNumberToObject(it, "max", dp.max_temp);
        cJSON_AddStringToObject(it, "skycon", dp.skycon.c_str());
        cJSON_AddStringToObject(it, "skycon_cn", watch_weather::skycon_to_cn(dp.skycon).c_str());
        cJSON_AddItemToArray(darr, it);
    }

    cJSON *carr = cJSON_AddArrayToObject(root, "cities");
    for (size_t i = 0; i < cities.size(); ++i) {
        const auto &c = cities[i];
        cJSON *it = cJSON_CreateObject();
        cJSON_AddNumberToObject(it, "index", static_cast<double>(i));
        cJSON_AddStringToObject(it, "name", c.name.c_str());
        cJSON_AddNumberToObject(it, "lon", c.lon);
        cJSON_AddNumberToObject(it, "lat", c.lat);
        cJSON_AddBoolToObject(it, "has_cache", c.has_cache);
        cJSON_AddNumberToObject(it, "temp", c.cached_temp);
        cJSON_AddNumberToObject(it, "min", c.cached_min);
        cJSON_AddNumberToObject(it, "max", c.cached_max);
        cJSON_AddItemToArray(carr, it);
    }
    return send_json(req, root);
}

esp_err_t handle_weather_post(httpd_req_t *req)
{
    cJSON *body = nullptr;
    std::string err;
    if (!read_json_body(req, &body, err)) {
        return send_error_json(req, "400 Bad Request", err);
    }
    auto &ws = watch_weather::WeatherService::get_instance();
    cJSON *ja = cJSON_GetObjectItemCaseSensitive(body, "action");
    const std::string action = (cJSON_IsString(ja) && ja->valuestring) ? ja->valuestring : "refresh";
    bool ok = true;
    std::string msg = "OK";

    if (action == "refresh") {
        ok = ws.fetch_now_sync();
        msg = ok ? "彩云天气已更新" : ws.snapshot().error;
    } else if (action == "select_city") {
        cJSON *ji = cJSON_GetObjectItemCaseSensitive(body, "index");
        const int idx = cJSON_IsNumber(ji) ? ji->valueint : -1;
        ok = ws.select_city(idx, false);
        if (ok) {
            msg = ws.request_refresh(true) ? "已切换城市，天气更新中" : "已切换城市，暂时无法刷新";
        } else {
            msg = "城市索引无效";
        }
    } else if (action == "add_city") {
        cJSON *jn = cJSON_GetObjectItemCaseSensitive(body, "name");
        cJSON *jlo = cJSON_GetObjectItemCaseSensitive(body, "lon");
        cJSON *jla = cJSON_GetObjectItemCaseSensitive(body, "lat");
        cJSON *jsel = cJSON_GetObjectItemCaseSensitive(body, "select");
        const std::string name = (cJSON_IsString(jn) && jn->valuestring) ? jn->valuestring : "";
        const double lon = cJSON_IsNumber(jlo) ? jlo->valuedouble : 999.0;
        const double lat = cJSON_IsNumber(jla) ? jla->valuedouble : 999.0;
        const bool sel = cJSON_IsTrue(jsel);
        ok = ws.add_city(name, lon, lat, sel);
        msg = ok ? "城市已保存" : "城市名或经纬度无效，或已达上限(6个)";
    } else if (action == "delete_city") {
        cJSON *ji = cJSON_GetObjectItemCaseSensitive(body, "index");
        const int idx = cJSON_IsNumber(ji) ? ji->valueint : -1;
        ok = ws.remove_city(idx);
        msg = ok ? "已删除城市" : "至少需保留 1 个城市";
    } else {
        ok = false;
        msg = "未知天气操作";
    }
    cJSON_Delete(body);

    cJSON *resp = cJSON_CreateObject();
    cJSON_AddBoolToObject(resp, "ok", ok);
    cJSON_AddStringToObject(resp, "message", msg.c_str());
    return send_json(req, resp, ok ? "200 OK" : "400 Bad Request");
}

esp_err_t handle_diag_bmi270(httpd_req_t *req)
{
    cJSON *root = cJSON_CreateObject();
    cJSON_AddBoolToObject(root, "ok", true);
    cJSON_AddBoolToObject(root, "probed_live", false);
    cJSON_AddStringToObject(root, "reason", "3 cold boots, 30 reads with camera off: BMI270 identity not confirmed");
    cJSON_AddNumberToObject(root, "gpio10_level", -1);
    cJSON_AddNumberToObject(root, "camera_leases", camera_capture::active_leases());
    cJSON_AddNumberToObject(root, "ok_count", 0);
    cJSON_AddNumberToObject(root, "match_0x24_count", 0);
    cJSON_AddBoolToObject(root, "confirmed_bmi270", false);
    cJSON_AddStringToObject(root, "policy", "camera-only");
    cJSON_AddArrayToObject(root, "samples");
    return send_json(req, root);
}

esp_err_t handle_music_search(httpd_req_t *req)
{
    cJSON *body = nullptr;
    std::string err;
    if (!read_json_body(req, &body, err)) {
        return send_error_json(req, "400 Bad Request", err);
    }
    cJSON *jq = cJSON_GetObjectItemCaseSensitive(body, "query");
    cJSON *js = cJSON_GetObjectItemCaseSensitive(body, "source");
    const std::string query = (cJSON_IsString(jq) && jq->valuestring) ? jq->valuestring : "";
    const std::string source = (cJSON_IsString(js) && js->valuestring) ? js->valuestring : "auto";
    cJSON_Delete(body);

    const auto res = media::MusicSession::get_instance().search_sync(query, source);
    cJSON *root = cJSON_CreateObject();
    cJSON_AddBoolToObject(root, "ok", res.ok);
    if (!res.error.empty()) {
        cJSON_AddStringToObject(root, "error", res.error.c_str());
    }
    cJSON *arr = cJSON_AddArrayToObject(root, "candidates");
    for (const auto &t : res.candidates) {
        cJSON *it = cJSON_CreateObject();
        cJSON_AddStringToObject(it, "track_id", t.track_id.c_str());
        cJSON_AddStringToObject(it, "title", t.title.c_str());
        cJSON_AddStringToObject(it, "artist", t.artist.c_str());
        cJSON_AddStringToObject(it, "source", media::music_source_name(t.source));
        cJSON_AddStringToObject(it, "source_label", t.source_label.c_str());
        cJSON_AddBoolToObject(it, "downloaded", t.downloaded);
        cJSON_AddItemToArray(arr, it);
    }
    return send_json(req, root);
}

esp_err_t handle_music_play(httpd_req_t *req)
{
    if (watch_intercom::foreground_call() || watch_intercom::monitor_talking()) return send_error_json(req, "409 Conflict", "通话占用音频输出");
    cJSON *body = nullptr;
    std::string err;
    if (!read_json_body(req, &body, err)) {
        return send_error_json(req, "400 Bad Request", err);
    }
    cJSON *jid = cJSON_GetObjectItemCaseSensitive(body, "track_id");
    cJSON *jui = cJSON_GetObjectItemCaseSensitive(body, "open_ui");
    const std::string tid = (cJSON_IsString(jid) && jid->valuestring) ? jid->valuestring : "";
    const bool open_ui = cJSON_IsTrue(jui);
    cJSON_Delete(body);

    const auto res = media::MusicSession::get_instance().play_track_id(tid, open_ui);
    if (!res.ok) {
        return send_error_json(req, "400 Bad Request", res.error.empty() ? "播放失败" : res.error);
    }
    cJSON *root = cJSON_CreateObject();
    cJSON_AddBoolToObject(root, "ok", true);
    return send_json(req, root);
}

esp_err_t handle_music_control(httpd_req_t *req)
{
    if (watch_intercom::foreground_call() || watch_intercom::monitor_talking()) return send_error_json(req, "409 Conflict", "通话占用音频输出");
    cJSON *body = nullptr;
    std::string err;
    if (!read_json_body(req, &body, err)) {
        return send_error_json(req, "400 Bad Request", err);
    }
    cJSON *ja = cJSON_GetObjectItemCaseSensitive(body, "action");
    std::string action = (cJSON_IsString(ja) && ja->valuestring) ? ja->valuestring : "";
    cJSON_Delete(body);

    auto &ms = media::MusicSession::get_instance();
    if (action == "prev") {
        action = "previous";
    } else if (action == "toggle") {
        const auto st = ms.snapshot(false);
        action = (st.state == media::PlayStatus::Playing || st.state == media::PlayStatus::Buffering)
                     ? "pause" : "resume";
    }
    const auto res = ms.control(action);
    if (!res.ok) {
        return send_error_json(req, "400 Bad Request", res.error.empty() ? "控制失败" : res.error);
    }
    cJSON *root = cJSON_CreateObject();
    cJSON_AddBoolToObject(root, "ok", true);
    return send_json(req, root);
}

esp_err_t handle_music_download(httpd_req_t *req)
{
    cJSON *body = nullptr;
    std::string err;
    if (!read_json_body(req, &body, err)) {
        return send_error_json(req, "400 Bad Request", err);
    }
    cJSON *jid = cJSON_GetObjectItemCaseSensitive(body, "track_id");
    const std::string tid = (cJSON_IsString(jid) && jid->valuestring) ? jid->valuestring : "";
    cJSON_Delete(body);

    const auto res = media::MusicSession::get_instance().download_track(tid);
    if (!res.ok) {
        return send_error_json(req, res.status == "busy" ? "409 Conflict" : "400 Bad Request",
                               res.message.empty() ? "下载失败" : res.message);
    }
    cJSON *root = cJSON_CreateObject();
    cJSON_AddBoolToObject(root, "ok", true);
    cJSON_AddNumberToObject(root, "request_id", res.request_id);
    cJSON_AddStringToObject(root, "status", res.status.c_str());
    cJSON_AddStringToObject(root, "message", res.message.c_str());
    return send_json(req, root);
}

esp_err_t handle_files_list(httpd_req_t *req)
{
    storage::mount();
    storage::SdAccess sd;
    if (!sd) {
        return send_error_json(req, "503 Service Unavailable", "SD卡未挂载");
    }
    std::string raw_dir = "/sdcard";
    get_query_param(req, "dir", raw_dir);
    if (raw_dir.empty()) raw_dir = "/sdcard";

    std::string dir_path;
    if (!normalize_user_sd_path(raw_dir, dir_path)) {
        return send_error_json(req, "400 Bad Request", "非法路径，仅允许访问 /sdcard");
    }

    DIR *dir = opendir(dir_path.c_str());
    if (!dir) {
        return send_error_json(req, "404 Not Found", "目录不存在");
    }

    struct Entry {
        std::string name;
        bool is_dir = false;
        size_t size = 0;
    };
    std::vector<Entry> entries;
    while (const auto *ent = readdir(dir)) {
        if (ent->d_name[0] == '.') continue;
        Entry e;
        e.name = ent->d_name;
        const std::string full = dir_path + "/" + e.name;
        struct stat st{};
        if (stat(full.c_str(), &st) == 0) {
            e.is_dir = S_ISDIR(st.st_mode);
            e.size = e.is_dir ? 0 : static_cast<size_t>(st.st_size);
        }
        entries.push_back(std::move(e));
        if (entries.size() >= kMaxListEntries) break;
    }
    closedir(dir);

    std::sort(entries.begin(), entries.end(), [](const Entry &a, const Entry &b) {
        if (a.is_dir != b.is_dir) return a.is_dir > b.is_dir;
        return strcasecmp(a.name.c_str(), b.name.c_str()) < 0;
    });

    cJSON *root = cJSON_CreateObject();
    cJSON_AddBoolToObject(root, "ok", true);
    cJSON_AddStringToObject(root, "dir", dir_path.c_str());
    cJSON *arr = cJSON_AddArrayToObject(root, "entries");
    for (const auto &e : entries) {
        cJSON *it = cJSON_CreateObject();
        cJSON_AddStringToObject(it, "name", e.name.c_str());
        cJSON_AddBoolToObject(it, "is_dir", e.is_dir);
        cJSON_AddNumberToObject(it, "size", static_cast<double>(e.size));
        cJSON_AddItemToArray(arr, it);
    }
    return send_json(req, root);
}

bool parse_file_range(std::string_view range, size_t size, size_t &start, size_t &end)
{
    if (!size || !range.starts_with("bytes=")) return false;
    range.remove_prefix(6);
    const auto dash = range.find('-');
    if (dash == std::string_view::npos) return false;
    const auto first = range.substr(0, dash);
    const auto last = range.substr(dash + 1);
    const auto parse = [](std::string_view value, uint64_t &number) {
        if (value.empty()) return false;
        const auto *finish = value.data() + value.size();
        const auto result = std::from_chars(value.data(), finish, number);
        return result.ec == std::errc{} && result.ptr == finish;
    };

    uint64_t left = 0;
    uint64_t right = size - 1;
    if (first.empty()) {
        uint64_t suffix = 0;
        if (!parse(last, suffix) || !suffix) return false;
        left = suffix >= size ? 0 : size - suffix;
    } else if (!parse(first, left) || left >= size ||
               (!last.empty() && (!parse(last, right) || right < left))) {
        return false;
    }
    start = static_cast<size_t>(left);
    end = static_cast<size_t>(std::min<uint64_t>(right, size - 1));
    return true;
}

esp_err_t handle_files_raw(httpd_req_t *req)
{
    storage::mount();
    storage::SdAccess sd;
    if (!sd) {
        return send_error_json(req, "503 Service Unavailable", "SD卡未挂载");
    }
    std::string raw_path;
    if (!get_query_param(req, "path", raw_path)) {
        return send_error_json(req, "400 Bad Request", "Missing path");
    }
    std::string path;
    if (!normalize_user_sd_path(raw_path, path)) {
        return send_error_json(req, "400 Bad Request", "非法路径");
    }

    struct stat st{};
    if (stat(path.c_str(), &st) != 0 || S_ISDIR(st.st_mode)) {
        return send_error_json(req, "404 Not Found", "文件不存在");
    }
    FILE *f = fopen(path.c_str(), "rb");
    if (!f) {
        return send_error_json(req, "500 Internal Server Error", "无法打开文件");
    }
    if (fstat(fileno(f), &st) != 0 || !S_ISREG(st.st_mode) || st.st_size < 0) {
        fclose(f);
        return send_error_json(req, "500 Internal Server Error", "无法读取文件信息");
    }
    const size_t total_size = static_cast<size_t>(st.st_size);

    // Optional HTTP Range support for audio/video seeking in browser
    size_t range_start = 0;
    size_t range_end = (total_size > 0) ? (total_size - 1) : 0;
    const bool partial = httpd_req_get_hdr_value_len(req, "Range") > 0;
    char range_hdr[64] = {};
    if (partial && (httpd_req_get_hdr_value_str(req, "Range", range_hdr, sizeof(range_hdr)) != ESP_OK ||
                    !parse_file_range(range_hdr, total_size, range_start, range_end))) {
        fclose(f);
        char content_range[48]{};
        snprintf(content_range, sizeof(content_range), "bytes */%zu", total_size);
        httpd_resp_set_hdr(req, "Content-Range", content_range);
        return send_error_json(req, "416 Range Not Satisfiable", "无效的文件字节范围");
    }

    if (range_start > LONG_MAX || (range_start > 0 && fseek(f, static_cast<long>(range_start), SEEK_SET) != 0)) {
        fclose(f);
        return send_error_json(req, "500 Internal Server Error", "无法定位文件字节范围");
    }

    httpd_resp_set_type(req, mime_for_path(path));
    httpd_resp_set_hdr(req, "Accept-Ranges", "bytes");
    std::string dl;
    std::string disp_hdr;
    if (get_query_param(req, "download", dl) && dl == "1") {
        const size_t slash = path.find_last_of('/');
        const std::string fname = (slash != std::string::npos) ? path.substr(slash + 1) : "file.bin";
        disp_hdr = "attachment; filename=\"" + fname + "\"";
        httpd_resp_set_hdr(req, "Content-Disposition", disp_hdr.c_str());
    }

    char cr_hdr[96] = {};
    if (partial) {
        httpd_resp_set_status(req, "206 Partial Content");
        snprintf(cr_hdr, sizeof(cr_hdr), "bytes %zu-%zu/%zu", range_start, range_end, total_size);
        httpd_resp_set_hdr(req, "Content-Range", cr_hdr);
    }

    uint8_t *buf = static_cast<uint8_t *>(heap_caps_malloc(kChunkBytes, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
    if (!buf) {
        fclose(f);
        return send_error_json(req, "500 Internal Server Error", "OOM");
    }

    size_t remaining = (total_size == 0) ? 0 : (range_end - range_start + 1);
    esp_err_t ret = ESP_OK;
    while (remaining > 0) {
        const size_t to_read = std::min(remaining, kChunkBytes);
        const size_t rd = fread(buf, 1, to_read, f);
        if (rd == 0) break;
        ret = httpd_resp_send_chunk(req, reinterpret_cast<const char *>(buf), rd);
        if (ret != ESP_OK) break;
        remaining -= rd;
    }
    if (ret == ESP_OK) {
        ret = remaining == 0 && !ferror(f) ? httpd_resp_send_chunk(req, nullptr, 0) : ESP_FAIL;
    }

    heap_caps_free(buf);
    fclose(f);
    return ret;
}

esp_err_t handle_files_upload(httpd_req_t *req)
{
    storage::mount();
    storage::SdAccess sd;
    if (!sd) {
        return send_error_json(req, "503 Service Unavailable", "SD卡未挂载");
    }
    std::string raw_dir, name;
    if (!get_query_param(req, "dir", raw_dir) || !get_query_param(req, "name", name)) {
        return send_error_json(req, "400 Bad Request", "Missing dir or name");
    }
    std::string dir_path;
    if (!normalize_user_sd_path(raw_dir, dir_path) || !is_valid_filename(name)) {
        return send_error_json(req, "400 Bad Request", "非法目录或文件名");
    }
    if (req->content_len <= 0) {
        return send_error_json(req, "400 Bad Request", "空文件不支持上传");
    }

    const uint64_t free_bytes = static_cast<uint64_t>(storage::free_kb()) * 1024ULL;
    if (free_bytes < static_cast<uint64_t>(req->content_len) + kUploadFreeMarginBytes) {
        return send_error_json(req, "507 Insufficient Storage", "SD卡剩余空间不足（需保留至少4MB余量）");
    }

    mkdir(dir_path.c_str(), 0777);
    const std::string target = dir_path + "/" + name;
    struct stat existing{};
    if (stat(target.c_str(), &existing) == 0) {
        return send_error_json(req, "409 Conflict", "目标文件已存在");
    }
    const std::string part = dir_path + "/." + name + ".upload.part";

    const int fd = open(part.c_str(), O_WRONLY | O_CREAT | O_TRUNC, 0600);
    if (fd < 0) {
        return send_error_json(req, "500 Internal Server Error", "无法创建临时写入文件");
    }
    constexpr uint32_t kUploadCaps = MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT;
    size_t alignment = 0;
    esp_cache_get_alignment(kUploadCaps, &alignment);
    auto *buf = static_cast<uint8_t *>(heap_caps_aligned_alloc(std::max(alignment, alignof(void *)),
                                                              kUploadChunkBytes, kUploadCaps));
    if (!buf) {
        close(fd);
        unlink(part.c_str());
        return send_error_json(req, "500 Internal Server Error", "OOM");
    }

    auto &downloader = media::MusicDownloader::get_instance();
    downloader.set_lan_upload_boost(true);
    const auto started_us = esp_timer_get_time();
    int64_t receive_us = 0;
    int64_t write_us = 0;
    size_t remaining = static_cast<size_t>(req->content_len);
    size_t buffered = 0;
    bool ok = true;
    std::string err;
    while (remaining > 0) {
        const size_t want = std::min(remaining, kUploadChunkBytes - buffered);
        const auto receive_start = esp_timer_get_time();
        const int r = httpd_req_recv(req, reinterpret_cast<char *>(buf + buffered), want);
        receive_us += esp_timer_get_time() - receive_start;
        if (r <= 0) {
            ok = false;
            err = r == HTTPD_SOCK_ERR_TIMEOUT ? "上传接收超时" : "客户端连接中断";
            break;
        }
        remaining -= static_cast<size_t>(r);
        buffered += static_cast<size_t>(r);
        if (buffered == kUploadChunkBytes || remaining == 0) {
            // Send aligned full blocks directly to FatFS, without a stdio staging buffer.
            const auto write_start = esp_timer_get_time();
            const auto written = write(fd, buf, buffered);
            write_us += esp_timer_get_time() - write_start;
            if (written != static_cast<ssize_t>(buffered)) {
                ok = false;
                err = "写入SD卡失败";
                break;
            }
            buffered = 0;
        }
    }

    downloader.set_lan_upload_boost(false);
    const int close_rc = close(fd);
    heap_caps_free(buf);
    if (!ok || close_rc != 0) {
        unlink(part.c_str());
        return send_error_json(req, "500 Internal Server Error", err.empty() ? "文件关闭刷盘失败" : err);
    }

    const auto commit = storage::publish_new_file(part, target, req->content_len);
    if (commit != storage::PublishResult::Saved) {
        unlink(part.c_str());
        if (commit == storage::PublishResult::Exists) {
            return send_error_json(req, "409 Conflict", "目标文件已存在");
        }
        return send_error_json(req, "500 Internal Server Error", "文件保存失败");
    }

    // Auto-refresh watch MusicSession library if an audio file was uploaded
    if ((dir_path == "/sdcard/music" || dir_path == "/sdcard") && has_audio_ext(name)) {
        const auto refresh = [] { media::MusicSession::get_instance().scan_local_tracks(); };
        if (!Display::get_instance().send_storage_task(refresh)) refresh();
    }

    ESP_LOGI(TAG, "LAN upload %u B in %lld ms (receive %lld ms, SD write %lld ms)",
             static_cast<unsigned>(req->content_len), (esp_timer_get_time() - started_us) / 1000,
             receive_us / 1000, write_us / 1000);
    cJSON *root = cJSON_CreateObject();
    cJSON_AddBoolToObject(root, "ok", true);
    cJSON_AddStringToObject(root, "path", target.c_str());
    cJSON_AddNumberToObject(root, "size", static_cast<double>(req->content_len));
    cJSON_AddNumberToObject(root, "receive_ms", static_cast<double>(receive_us) / 1000);
    cJSON_AddNumberToObject(root, "write_ms", static_cast<double>(write_us) / 1000);
    return send_json(req, root);
}

esp_err_t handle_files_mkdir(httpd_req_t *req)
{
    storage::mount();
    storage::SdAccess sd;
    if (!sd) {
        return send_error_json(req, "503 Service Unavailable", "SD卡未挂载");
    }
    cJSON *body = nullptr;
    std::string err;
    if (!read_json_body(req, &body, err)) {
        return send_error_json(req, "400 Bad Request", err);
    }
    cJSON *jd = cJSON_GetObjectItemCaseSensitive(body, "dir");
    cJSON *jn = cJSON_GetObjectItemCaseSensitive(body, "name");
    const std::string raw_dir = (cJSON_IsString(jd) && jd->valuestring) ? jd->valuestring : "/sdcard";
    const std::string name = (cJSON_IsString(jn) && jn->valuestring) ? jn->valuestring : "";
    cJSON_Delete(body);

    std::string dir_path;
    if (!normalize_user_sd_path(raw_dir, dir_path) || !is_valid_filename(name)) {
        return send_error_json(req, "400 Bad Request", "非法目录名");
    }
    const std::string full = dir_path + "/" + name;
    if (mkdir(full.c_str(), 0777) != 0) {
        return send_error_json(req, "400 Bad Request", "创建目录失败（可能已存在）");
    }
    cJSON *root = cJSON_CreateObject();
    cJSON_AddBoolToObject(root, "ok", true);
    cJSON_AddStringToObject(root, "path", full.c_str());
    return send_json(req, root);
}

esp_err_t handle_files_delete(httpd_req_t *req)
{
    storage::mount();
    storage::SdAccess sd;
    if (!sd) {
        return send_error_json(req, "503 Service Unavailable", "SD卡未挂载");
    }
    cJSON *body = nullptr;
    std::string err;
    if (!read_json_body(req, &body, err)) {
        return send_error_json(req, "400 Bad Request", err);
    }
    cJSON *jp = cJSON_GetObjectItemCaseSensitive(body, "path");
    const std::string raw_path = (cJSON_IsString(jp) && jp->valuestring) ? jp->valuestring : "";
    cJSON_Delete(body);

    const int status = storage::delete_user_path(raw_path, err);
    if (status != 200) {
        const char *http = status == 403 ? "403 Forbidden" : status == 404 ? "404 Not Found" :
                           status == 409 ? "409 Conflict" : "400 Bad Request";
        return send_error_json(req, http, err);
    }
    cJSON *root = cJSON_CreateObject();
    cJSON_AddBoolToObject(root, "ok", true);
    return send_json(req, root);
}

/* ==================== Port 81 MJPEG Stream Handler ==================== */

esp_err_t handle_mjpeg_stream(httpd_req_t *req)
{
    const auto cookie = header(req, "Cookie", 512);
    if (!valid_host(req, true) || !session_matches(cookie)) {
        return send_error_json(req, "401 Unauthorized", "Pairing required");
    }
    if (!watch_config::get().web_stream_enabled) {
        httpd_resp_set_status(req, "403 Forbidden");
        httpd_resp_sendstr(req, "Camera LAN sharing disabled");
        return ESP_OK;
    }
    if (s_stream_active.exchange(true, std::memory_order_acq_rel)) {
        httpd_resp_set_status(req, "503 Service Unavailable");
        httpd_resp_sendstr(req, "Stream busy (single viewer only)");
        return ESP_OK;
    }
    s_stream_abort.store(false, std::memory_order_release);

    struct StreamGuard {
        bool leased = false;
        ~StreamGuard()
        {
            if (leased) {
                camera_capture::release(camera_capture::Lease::WebStream);
            }
            s_stream_fps_x10.store(0, std::memory_order_release);
            s_stream_active.store(false, std::memory_order_release);
        }
    } guard;

    if (!camera_capture::acquire(camera_capture::Lease::WebStream)) {
        httpd_resp_set_status(req, "503 Service Unavailable");
        httpd_resp_sendstr(req, "Camera start failed");
        return ESP_FAIL;
    }
    guard.leased = true;

    /* Eliminate 40-200ms TCP Nagle + Delayed-ACK stalls per MJPEG frame. */
    const int sockfd = httpd_req_to_sockfd(req);
    if (sockfd >= 0) {
        int nodelay = 1;
        setsockopt(sockfd, IPPROTO_TCP, TCP_NODELAY, &nodelay, sizeof(nodelay));
    }

    static constexpr const char kStreamRespHdr[] =
        "HTTP/1.1 200 OK\r\n"
        "Content-Type: multipart/x-mixed-replace;boundary=frame\r\n"
        "Cache-Control: no-store\r\n"
        "Connection: close\r\n\r\n";

    auto send_all = [req](const char *buf, size_t len) -> bool {
        size_t sent = 0;
        while (sent < len) {
            const int r = httpd_send(req, buf + sent, len - sent);
            if (r <= 0) return false;
            sent += static_cast<size_t>(r);
        }
        return true;
    };

    if (!send_all(kStreamRespHdr, sizeof(kStreamRespHdr) - 1)) {
        return ESP_FAIL;
    }

    std::vector<uint8_t> jpg;
    jpg.reserve(32 * 1024);
    std::vector<char> pkt;
    pkt.reserve(36 * 1024);

    ESP_LOGI(TAG, "MJPEG viewer connected on port %u (TCP_NODELAY=1)", kStreamPort);
    uint32_t last_cap_seq = 0;
    int64_t fps_win_us = esp_timer_get_time();
    int fps_frames = 0;

    while (!s_stream_abort.load(std::memory_order_acquire) && session_matches(cookie)) {
        const auto cfg = watch_config::get();
        if (!cfg.web_stream_enabled) {
            break;
        }
        const int64_t t0 = esp_timer_get_time();

        /* Wait briefly for a fresh camera frame instead of re-encoding stale frames. */
        uint32_t cur_seq = camera_capture::frame_count();
        for (int wait = 0; wait < 12 && cur_seq == last_cap_seq && !s_stream_abort.load(std::memory_order_acquire); ++wait) {
            vTaskDelay(pdMS_TO_TICKS(5));
            cur_seq = camera_capture::frame_count();
        }
        last_cap_seq = cur_seq;

        if (camera_capture::capture_jpeg_frame(jpg, cfg.cam_quality, false) && !jpg.empty()) {
            char part_hdr[128];
            const int hlen = snprintf(part_hdr, sizeof(part_hdr),
                                      "--frame\r\nContent-Type: image/jpeg\r\nContent-Length: %u\r\n\r\n",
                                      (unsigned)jpg.size());
            pkt.resize(static_cast<size_t>(hlen) + jpg.size() + 2);
            std::memcpy(pkt.data(), part_hdr, static_cast<size_t>(hlen));
            std::memcpy(pkt.data() + hlen, jpg.data(), jpg.size());
            pkt[static_cast<size_t>(hlen) + jpg.size()] = '\r';
            pkt[static_cast<size_t>(hlen) + jpg.size() + 1] = '\n';

            if (!send_all(pkt.data(), pkt.size())) {
                break;
            }
            fps_frames++;
            const int64_t now_us = esp_timer_get_time();
            if (now_us - fps_win_us >= 1000000LL) {
                const int fps_x10 = static_cast<int>((fps_frames * 10000000LL) / (now_us - fps_win_us));
                s_stream_fps_x10.store(fps_x10, std::memory_order_release);
                fps_frames = 0;
                fps_win_us = now_us;
            }
        }

        const int period_ms = std::max(33, 1000 / std::clamp(cfg.cam_stream_fps, 2, 25));
        const int elapsed_ms = static_cast<int>((esp_timer_get_time() - t0) / 1000);
        if (period_ms > elapsed_ms) {
            vTaskDelay(pdMS_TO_TICKS(period_ms - elapsed_ms));
        } else {
            taskYIELD();
        }
    }
    ESP_LOGI(TAG, "MJPEG viewer disconnected");
    return ESP_OK;
}

} // namespace

WebConsole &WebConsole::get_instance()
{
    static WebConsole inst;
    return inst;
}

std::string WebConsole::current_ip()
{
    esp_netif_t *netif = esp_netif_get_handle_from_ifkey("WIFI_STA_DEF");
    if (!netif) return "";
    esp_netif_ip_info_t ip{};
    if (esp_netif_get_ip_info(netif, &ip) != ESP_OK || ip.ip.addr == 0) {
        return "";
    }
    char buf[24];
    snprintf(buf, sizeof(buf), IPSTR, IP2STR(&ip.ip));
    return buf;
}

std::string WebConsole::negotiated_phy_mode()
{
    wifi_phy_mode_t phy = WIFI_PHY_MODE_11B;
    if (esp_wifi_sta_get_negotiated_phymode(&phy) != ESP_OK) {
        return "Offline";
    }
    switch (phy) {
    case WIFI_PHY_MODE_HE20:  return "Wi-Fi 6 (11ax)";
    case WIFI_PHY_MODE_VHT20: return "Wi-Fi 5 (11ac)";
    case WIFI_PHY_MODE_HT40:  return "Wi-Fi 4 (11n HT40)";
    case WIFI_PHY_MODE_HT20:  return "Wi-Fi 4 (11n HT20)";
    case WIFI_PHY_MODE_11G:   return "11g";
    case WIFI_PHY_MODE_11A:   return "11a";
    case WIFI_PHY_MODE_11B:   return "11b";
    case WIFI_PHY_MODE_LR:    return "LR";
    default:                  return "Wi-Fi";
    }
}

bool WebConsole::start()
{
    std::lock_guard<std::mutex> lock(s_srv_mu);
    if (s_ctrl_srv != nullptr && s_stream_srv != nullptr) {
        return true;
    }

    if (s_ctrl_srv == nullptr) {
        httpd_config_t cfg = HTTPD_DEFAULT_CONFIG();
        cfg.server_port = kControlPort;
        cfg.ctrl_port = ESP_HTTPD_DEF_CTRL_PORT;
        cfg.max_open_sockets = 4;
        cfg.lru_purge_enable = true;
        cfg.max_uri_handlers = 28;
        cfg.stack_size = 8192;
        cfg.task_priority = 4;
        cfg.core_id = 0;
        cfg.task_caps = MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT;
        cfg.send_wait_timeout = 5;
        cfg.recv_wait_timeout = 5;

        esp_err_t err = httpd_start(&s_ctrl_srv, &cfg);
        if (err != ESP_OK) {
            ESP_LOGE(TAG, "Failed to start control httpd on port %u: %s", kControlPort, esp_err_to_name(err));
            return false;
        }

        static const httpd_uri_t uris[] = {
            {"/api/local/session",   HTTP_POST, handle_pair,            nullptr},
            {"/api/local/pairing-prompt", HTTP_POST, handle_pairing_prompt, nullptr},
            {"/",                    HTTP_GET,  handle_index,           nullptr},
            {"/api/status",          HTTP_GET,  handle_status,          nullptr},
            {"/api/config",          HTTP_GET,  handle_get_config,      nullptr},
            {"/api/config",          HTTP_POST, handle_post_config,     nullptr},
            {"/api/control",         HTTP_POST, handle_control,         nullptr},
            {"/api/notify",          HTTP_GET,  handle_notify_get,      nullptr},
            {"/api/notify",          HTTP_POST, handle_notify_post,     nullptr},
            {"/api/alarms",          HTTP_GET,  handle_alarms_get,      nullptr},
            {"/api/alarms",          HTTP_POST, handle_alarms_post,     nullptr},
            {"/api/weather",         HTTP_GET,  handle_weather_get,     nullptr},
            {"/api/weather",         HTTP_POST, handle_weather_post,    nullptr},
            {"/api/camera/snapshot", HTTP_GET,  handle_camera_snapshot, nullptr},
            {"/api/music/status",    HTTP_GET,  handle_music_status,    nullptr},
            {"/api/music/tracks",    HTTP_GET,  handle_music_tracks,    nullptr},
            {"/api/music/search",    HTTP_POST, handle_music_search,    nullptr},
            {"/api/music/play",      HTTP_POST, handle_music_play,      nullptr},
            {"/api/music/control",   HTTP_POST, handle_music_control,   nullptr},
            {"/api/music/download",  HTTP_POST, handle_music_download,  nullptr},
            {"/api/files/list",      HTTP_GET,  handle_files_list,      nullptr},
            {"/api/files/raw",       HTTP_GET,  handle_files_raw,       nullptr},
            {"/api/files/upload",    HTTP_POST, handle_files_upload,    nullptr},
            {"/api/files/mkdir",     HTTP_POST, handle_files_mkdir,     nullptr},
            {"/api/files/delete",    HTTP_POST, handle_files_delete,    nullptr},
            {"/api/diag/bmi270",     HTTP_GET,  handle_diag_bmi270,     nullptr},
        };
        for (const auto &u : uris) {
            httpd_uri_t route = u;
            if (u.handler != handle_index && u.handler != handle_pair && u.handler != handle_pairing_prompt) {
                route.handler = require_session;
                route.user_ctx = const_cast<httpd_uri_t *>(&u);
            }
            if (httpd_register_uri_handler(s_ctrl_srv, &route) != ESP_OK) {
                ESP_LOGE(TAG, "Failed to register %s", u.uri);
                httpd_stop(s_ctrl_srv);
                s_ctrl_srv = nullptr;
                return false;
            }
        }
    }

    if (s_stream_srv == nullptr) {
        httpd_config_t scfg = HTTPD_DEFAULT_CONFIG();
        scfg.server_port = kStreamPort;
        scfg.ctrl_port = ESP_HTTPD_DEF_CTRL_PORT + 1;
        scfg.max_open_sockets = 2;
        scfg.lru_purge_enable = true;
        scfg.max_uri_handlers = 4;
        scfg.stack_size = 6144;
        scfg.task_priority = 6;
        scfg.core_id = 0;
        scfg.task_caps = MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT;
        scfg.send_wait_timeout = 3;
        scfg.recv_wait_timeout = 3;

        esp_err_t err = httpd_start(&s_stream_srv, &scfg);
        if (err != ESP_OK) {
            ESP_LOGW(TAG, "Failed to start MJPEG httpd on port %u: %s", kStreamPort, esp_err_to_name(err));
        } else {
            const httpd_uri_t stream_uri = {"/stream", HTTP_GET, handle_mjpeg_stream, nullptr};
            httpd_register_uri_handler(s_stream_srv, &stream_uri);
        }
    }

    const std::string ip = current_ip();
    ESP_LOGI(TAG, "Web Master Console ready: http://%s/ (MJPEG: http://%s:%u/stream, PHY=%s)",
             ip.empty() ? "0.0.0.0" : ip.c_str(),
             ip.empty() ? "0.0.0.0" : ip.c_str(),
             kStreamPort, negotiated_phy_mode().c_str());
    return true;
}

std::string WebConsole::begin_pairing()
{
    std::lock_guard<std::mutex> lock(s_lan_mu);
    char code[7]{};
    snprintf(code, sizeof(code), "%06u", static_cast<unsigned>(esp_random() % 1000000));
    s_pair_code = code;
    s_pair_attempts = 0;
    s_pair_expires_us = esp_timer_get_time() + 120000000;
    return s_pair_code;
}

int WebConsole::pairing_seconds_left(const std::string &code)
{
    std::lock_guard<std::mutex> lock(s_lan_mu);
    if (code.empty() || code != s_pair_code || s_pair_attempts >= 5) return 0;
    const int64_t remaining = s_pair_expires_us - esp_timer_get_time();
    return remaining > 0 ? static_cast<int>((remaining + 999999) / 1000000) : 0;
}

bool WebConsole::stop()
{
    {
        std::lock_guard<std::mutex> lock(s_lan_mu);
        s_pair_code.clear();
        s_session_token.clear();
    }
    s_stream_abort.store(true, std::memory_order_release);
    for (int i = 0; i < 20 && s_stream_active.load(std::memory_order_acquire); ++i) {
        vTaskDelay(pdMS_TO_TICKS(25));
    }
    std::lock_guard<std::mutex> lock(s_srv_mu);
    const auto stop_server = [](httpd_handle_t &server, uint16_t port) {
        if (server == nullptr) return;
        const auto result = httpd_stop(server);
        if (result == ESP_OK) server = nullptr;
        else ESP_LOGW(TAG, "HTTP server on port %u failed to stop: %s", unsigned(port), esp_err_to_name(result));
    };
    stop_server(s_stream_srv, kStreamPort);
    stop_server(s_ctrl_srv, kControlPort);
    if (!s_ctrl_srv && !s_stream_srv) ESP_LOGI(TAG, "Web Master Console stopped");
    return s_ctrl_srv == nullptr;
}

bool WebConsole::is_running() const
{
    std::lock_guard<std::mutex> lock(s_srv_mu);
    return s_ctrl_srv != nullptr;
}

bool WebConsole::is_stream_active() const
{
    return s_stream_active.load(std::memory_order_acquire);
}

bool WebConsole::set_stream_enabled(bool enabled)
{
    const bool saved = watch_config::update_and_save([enabled](watch_config::Config &c) {
        c.web_stream_enabled = enabled;
    });
    if (saved && !enabled) {
        s_stream_abort.store(true, std::memory_order_release);
    }
    return saved;
}

bool WebConsole::is_stream_enabled() const
{
    return watch_config::get().web_stream_enabled;
}

} // namespace web
