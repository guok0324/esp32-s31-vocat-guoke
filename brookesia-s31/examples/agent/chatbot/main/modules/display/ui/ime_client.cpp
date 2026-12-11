#include "modules/display/ui/ime_client.hpp"

#include <algorithm>
#include <cstdio>
#include <cstring>

#include "cJSON.h"
#include "esp_crt_bundle.h"
#include "esp_http_client.h"
#include "modules/display/screens/common.hpp"
#include "modules/display/ui/ui_theme.hpp"

namespace ime {
namespace {

bool read_limited_body(esp_http_client_handle_t client, std::string &out, size_t max_bytes)
{
    out.clear();
    char buf[512];
    while (out.size() < max_bytes) {
        const int r = esp_http_client_read(client, buf, sizeof(buf));
        if (r <= 0) break;
        const size_t take = std::min<size_t>(static_cast<size_t>(r), max_bytes - out.size());
        out.append(buf, take);
    }
    return !out.empty();
}

std::vector<std::string> parse_candidates(const std::string &resp, size_t max_count, const lv_font_t *font)
{
    std::vector<std::string> cands;
    cJSON *root = cJSON_ParseWithOpts(resp.c_str(), nullptr, true);
    if (!root) return cands;
    const cJSON *st = cJSON_GetArrayItem(root, 0);
    const cJSON *arr1 = cJSON_GetArrayItem(root, 1);
    const cJSON *item0 = arr1 ? cJSON_GetArrayItem(arr1, 0) : nullptr;
    const cJSON *list = item0 ? cJSON_GetArrayItem(item0, 1) : nullptr;
    if (cJSON_IsString(st) && std::strcmp(st->valuestring, "SUCCESS") == 0 && cJSON_IsArray(list)) {
        const int cnt = cJSON_GetArraySize(list);
        for (int i = 0; i < cnt && cands.size() < max_count; ++i) {
            const cJSON *ci = cJSON_GetArrayItem(list, i);
            if (cJSON_IsString(ci) && ci->valuestring[0]) {
                const std::string clean = font ? watch_ui::sanitize_text(ci->valuestring, font)
                                               : std::string(ci->valuestring);
                if (!clean.empty()) cands.push_back(clean);
            }
        }
    }
    cJSON_Delete(root);
    return cands;
}

}  // namespace

std::vector<std::string> query_pinyin(const std::string &pinyin, const lv_font_t *filter_font)
{
    std::vector<std::string> cands;
    if (pinyin.empty()) return cands;
    const std::string url = "https://inputtools.google.com/request?text=" + pinyin +
                            "&itc=zh-t-i0-pinyin&num=4&cp=0&cs=1&ie=utf-8&oe=utf-8";
    esp_http_client_config_t cfg = {};
    cfg.url = url.c_str();
    cfg.method = HTTP_METHOD_GET;
    cfg.timeout_ms = 2400;
    cfg.crt_bundle_attach = esp_crt_bundle_attach;
    cfg.buffer_size = 2048;
    cfg.buffer_size_tx = 512;

    esp_http_client_handle_t client = esp_http_client_init(&cfg);
    if (!client) return cands;
    if (esp_http_client_open(client, 0) == ESP_OK) {
        esp_http_client_fetch_headers(client);
        if (esp_http_client_get_status_code(client) == 200) {
            std::string resp;
            if (read_limited_body(client, resp, 4096)) {
                cands = parse_candidates(resp, 4, filter_font);
            }
        }
        esp_http_client_close(client);
    }
    esp_http_client_cleanup(client);
    return cands;
}

std::vector<std::string> query_handwriting(const std::vector<Stroke> &strokes, int w, int h,
                                           const lv_font_t *filter_font)
{
    std::vector<std::string> cands;
    if (strokes.empty()) return cands;

    char hdr[160];
    std::snprintf(hdr, sizeof(hdr),
                  "{\"options\":\"enable_pre_space\",\"requests\":[{\"writing_guide\":{"
                  "\"writing_area_width\":%d,\"writing_area_height\":%d},\"ink\":[",
                  w, h);
    std::string json(hdr);
    for (size_t si = 0; si < strokes.size(); ++si) {
        if (si > 0) json.push_back(',');
        std::string xs = "[", ys = "[";
        const auto &st = strokes[si];
        for (size_t pi = 0; pi < st.size(); ++pi) {
            if (pi > 0) {
                xs.push_back(',');
                ys.push_back(',');
            }
            char nb[16];
            std::snprintf(nb, sizeof(nb), "%d", static_cast<int>(st[pi].first));
            xs.append(nb);
            std::snprintf(nb, sizeof(nb), "%d", static_cast<int>(st[pi].second));
            ys.append(nb);
        }
        xs.push_back(']');
        ys.push_back(']');
        json += "[" + xs + "," + ys + ",[]]";
    }
    json += "],\"language\":\"zh_CN\"}]}";

    esp_http_client_config_t cfg = {};
    cfg.url = "https://inputtools.google.com/request?ime=handwriting&app=mobilesearch&cs=1&oe=UTF-8";
    cfg.method = HTTP_METHOD_POST;
    cfg.timeout_ms = 2800;
    cfg.crt_bundle_attach = esp_crt_bundle_attach;
    cfg.buffer_size = 2048;
    cfg.buffer_size_tx = 2048;

    esp_http_client_handle_t client = esp_http_client_init(&cfg);
    if (!client) return cands;
    esp_http_client_set_header(client, "Content-Type", "application/json");
    if (esp_http_client_open(client, static_cast<int>(json.size())) == ESP_OK) {
        esp_http_client_write(client, json.data(), static_cast<int>(json.size()));
        esp_http_client_fetch_headers(client);
        if (esp_http_client_get_status_code(client) == 200) {
            std::string resp;
            if (read_limited_body(client, resp, 4096)) {
                cands = parse_candidates(resp, 5, filter_font);
            }
        }
        esp_http_client_close(client);
    }
    esp_http_client_cleanup(client);
    return cands;
}

}  // namespace ime
