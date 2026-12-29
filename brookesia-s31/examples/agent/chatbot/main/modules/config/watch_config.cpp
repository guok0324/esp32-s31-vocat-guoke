#include "brookesia/service_display/service_display.hpp"
#include <atomic>
#include "modules/config/watch_config.hpp"

#include <algorithm>
#include <cctype>
#include <cstring>
#include <memory>
#include <mutex>
#include <new>
#include <vector>

#include "esp_app_desc.h"
#include "esp_log.h"
#include "esp_mac.h"
#include "esp_memory_utils.h"
#include "esp_random.h"
#include "freertos/FreeRTOS.h"
#include "freertos/idf_additions.h"
#include "freertos/queue.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "nvs.h"
#include "nvs_flash.h"
#include "modules/camera_capture.hpp"
#include "modules/display/display.hpp"
#include "modules/game/game_stats.hpp"
#include "modules/hardware/status_led.hpp"

namespace watch_config {
namespace {

constexpr const char *TAG = "WatchConfig";
constexpr const char *kNvsNamespace = "watch_cfg";

std::mutex s_mu;
Config s_cfg;
std::atomic<bool> s_saver{false};
std::mutex s_write_mu;
bool s_loaded = false;

std::string trim_copy(const std::string &in)
{
    size_t b = 0;
    while (b < in.size() && std::isspace(static_cast<unsigned char>(in[b]))) ++b;
    size_t e = in.size();
    while (e > b && std::isspace(static_cast<unsigned char>(in[e - 1]))) --e;
    return in.substr(b, e - b);
}

std::string utf8_truncate(const std::string &in, size_t max_bytes)
{
    if (in.size() <= max_bytes) return in;
    size_t n = max_bytes;
    while (n > 0 && (static_cast<unsigned char>(in[n]) & 0xC0) == 0x80) --n;
    return in.substr(0, n);
}

constexpr const char *kDefaultWheelTitle = "今天吃什么";
constexpr const char *kDefaultWheelOptions = "火锅|烧烤|拉面|麻辣烫|汉堡|轻食|川菜|奶茶";

void sanitize(Config &c)
{
    c.music_api_url = trim_copy(c.music_api_url);
    if (c.music_api_url.empty() ||
        (!c.music_api_url.starts_with("http://") && !c.music_api_url.starts_with("https://")) ||
        c.music_api_url.size() > 192) {
        c.music_api_url = "https://jkapi.com/api/music";
    }
    c.music_api_key = trim_copy(c.music_api_key);
    if (c.music_api_key.size() > 128) {
        c.music_api_key.resize(128);
    }
    c.music_platform = trim_copy(c.music_platform);
    if (c.music_platform.empty() || c.music_platform.size() > 16) {
        c.music_platform = "wy";
    }
    c.last_music_url = trim_copy(c.last_music_url);
    if (c.last_music_url.size() > 224) {
        c.last_music_url.resize(224);
    }
    c.caiyun_api_token = trim_copy(c.caiyun_api_token);
    if (c.caiyun_api_token.size() > 96) {
        c.caiyun_api_token.resize(96);
    }
    c.cam_quality = std::clamp(c.cam_quality, 35, 92);
    c.cam_stream_fps = std::clamp(c.cam_stream_fps, 2, 25);
    c.cam_orientation = c.cam_orientation & 3;
    c.ui_theme = std::clamp(c.ui_theme, 0, 2);
    c.wake_sensitivity = std::clamp(c.wake_sensitivity, 0, 2);
    switch (c.screen_timeout_sec) {
    case 0:
    case 30:
    case 60:
    case 180:
    case 300:
        break;
    default:
        c.screen_timeout_sec = 180;
        break;
    }
    c.cloud_secret = trim_copy(c.cloud_secret);
    if (c.cloud_secret.size() > 64) {
        c.cloud_secret.resize(64);
    }
    if (c.ota_channel != "beta") {
        c.ota_channel = "stable";
    }
    {
        std::string clean_bt;
        clean_bt.reserve(std::min<size_t>(c.bt_name.size(), 31));
        for (unsigned char ch : trim_copy(c.bt_name)) {
            if (ch >= 0x20 && ch <= 0x7E) {
                clean_bt.push_back(static_cast<char>(ch));
                if (clean_bt.size() >= 31) break;
            }
        }
        c.bt_name = trim_copy(clean_bt);
        if (c.bt_name.empty()) {
            c.bt_name = "ESP-VoCat-S31";
        }
    }
    c.wheel_title = sanitize_wheel_title(c.wheel_title);
    c.wheel_options = sanitize_wheel_options(c.wheel_options);
}

std::string read_nvs_str(nvs_handle_t h, const char *key, const std::string &fallback)
{
    size_t len = 0;
    if (nvs_get_str(h, key, nullptr, &len) != ESP_OK || len == 0 || len > 256) {
        return fallback;
    }
    std::string out(len, '\0');
    if (nvs_get_str(h, key, out.data(), &len) != ESP_OK) {
        return fallback;
    }
    while (!out.empty() && out.back() == '\0') {
        out.pop_back();
    }
    return out;
}

bool write_to_nvs_on_internal_stack(const Config &snapshot)
{
    nvs_handle_t h = 0;
    esp_err_t err = nvs_open(kNvsNamespace, NVS_READWRITE, &h);
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "nvs_open(RW) failed: %s", esp_err_to_name(err));
        return false;
    }
    bool ok = true;
    auto check_set = [&](const char *k, esp_err_t e) {
        if (e != ESP_OK) {
            ESP_LOGW(TAG, "nvs_set(%s) failed: %s", k, esp_err_to_name(e));
            ok = false;
        }
    };
    check_set("m_url", nvs_set_str(h, "m_url", snapshot.music_api_url.c_str()));
    check_set("m_key", nvs_set_str(h, "m_key", snapshot.music_api_key.c_str()));
    check_set("m_plat", nvs_set_str(h, "m_plat", snapshot.music_platform.c_str()));
    check_set("m_app", nvs_set_u8(h, "m_app", static_cast<uint8_t>(snapshot.default_music_app)));
    check_set("ne_hq", nvs_set_u8(h, "ne_hq", snapshot.netease_high_quality));
    check_set("m_last", nvs_set_str(h, "m_last", snapshot.last_music_url.c_str()));
    check_set("cy_tok", nvs_set_str(h, "cy_tok", snapshot.caiyun_api_token.c_str()));
    check_set("cam_q", nvs_set_i32(h, "cam_q", snapshot.cam_quality));
    check_set("cam_fps", nvs_set_i32(h, "cam_fps", snapshot.cam_stream_fps));
    check_set("cam_ori", nvs_set_i32(h, "cam_ori", snapshot.cam_orientation));
    check_set("monitor_page", nvs_set_u8(h, "monitor_page", snapshot.monitor_auto_open));
    check_set("monitor_allow", nvs_set_u8(h, "monitor_allow", snapshot.remote_monitor_allowed));
    check_set("cam_fs", nvs_set_u8(h, "cam_fs", snapshot.cam_fullscreen ? 1 : 0));
    check_set("cam_vsh", nvs_set_u8(h, "cam_vsh", snapshot.camera_voice_shutter ? 1 : 0));
    check_set("mus_vwk", nvs_set_u8(h, "mus_vwk", snapshot.music_voice_wake ? 1 : 0));
    check_set("shl_mwk", nvs_set_u8(h, "shl_mwk", snapshot.shell_music_wake ? 1 : 0));
    check_set("wk_sens", nvs_set_i32(h, "wk_sens", snapshot.wake_sensitivity));
    check_set("spk_dsp", nvs_set_u8(h, "spk_dsp", snapshot.speaker_anti_clip ? 1 : 0));
    check_set("st_led", nvs_set_u8(h, "st_led", snapshot.status_led_enabled ? 1 : 0));
    check_set("scr_tmo", nvs_set_i32(h, "scr_tmo", snapshot.screen_timeout_sec));
    check_set("scr_chg", nvs_set_u8(h, "scr_chg", snapshot.screen_on_charging ? 1 : 0));
    check_set("web_cam", nvs_set_u8(h, "web_cam", snapshot.web_stream_enabled ? 1 : 0));
    check_set("pwr_save", nvs_set_u8(h, "pwr_save", snapshot.power_saver ? 1 : 0));
    check_set("cc_ring", nvs_set_u8(h, "cc_ring", snapshot.cc_batt_ring ? 1 : 0));
    check_set("bt_en", nvs_set_u8(h, "bt_en", snapshot.bt_enabled ? 1 : 0));
    check_set("bt_name", nvs_set_str(h, "bt_name", snapshot.bt_name.c_str()));
    check_set("wf_cnt", nvs_set_u32(h, "wf_cnt", snapshot.woodfish_count));
    check_set("wf_mute", nvs_set_u8(h, "wf_mute", snapshot.woodfish_muted ? 1 : 0));
    check_set("ui_thm", nvs_set_i32(h, "ui_thm", snapshot.ui_theme));
    check_set("whl_tit", nvs_set_str(h, "whl_tit", snapshot.wheel_title.c_str()));
    check_set("whl_opt", nvs_set_str(h, "whl_opt", snapshot.wheel_options.c_str()));
    // The device credential is provisioned separately. Saving settings after
    // a failed NVS read must never overwrite the original identity.
    check_set("ota_ch", nvs_set_str(h, "ota_ch", snapshot.ota_channel.c_str()));
    check_set("ota_ignore", nvs_set_str(h, "ota_ignore", snapshot.ignored_ota_release.c_str()));
    check_set("unbind_gen", nvs_set_i32(h, "unbind_gen", snapshot.pending_unbind_generation));
    check_set("cld_gde", nvs_set_u8(h, "cld_gde", snapshot.cloud_guide_seen ? 1 : 0));
    check_set("cfg_rev", nvs_set_u32(h, "cfg_rev", snapshot.revision));
    if (ok) {
        err = nvs_commit(h);
        if (err != ESP_OK) {
            ESP_LOGW(TAG, "nvs_commit failed: %s", esp_err_to_name(err));
            ok = false;
        }
    }
    nvs_close(h);
    return ok;
}

void apply_live_settings(const Config &c)
{
    if (esp_brookesia::service::Display::get_instance().set_brightness_limit(c.power_saver ? 35 : 100)) {
        s_saver.store(c.power_saver);
    }
    camera_capture::set_orientation(c.cam_orientation);
    camera_capture::set_fullscreen_crop(c.cam_fullscreen);
    status_led::set_enabled(c.status_led_enabled);
}

/* ESP32-S31 rule (CONFIG_SPIRAM_XIP_FROM_PSRAM=n): BOTH NVS reads and writes disable SPI
 * cache and assert esp_task_stack_is_sane_cache_disabled().
 * Keep ONE persistent 2.8 KB internal-SRAM worker task created during early boot (when
 * internal SRAM is plentiful), so later saves from Cloud/Web tasks NEVER fail with OOM
 * even when runtime internal SRAM is fragmented down to ~10 KB! */
struct NvsJob {
    const std::function<bool()> *fn = nullptr;
    SemaphoreHandle_t done = nullptr;
    bool ok = false;
};

QueueHandle_t s_nvs_queue = nullptr;
TaskHandle_t s_nvs_task = nullptr;
std::mutex s_nvs_worker_mu;

void nvs_worker_loop(void *)
{
    NvsJob *job = nullptr;
    while (true) {
        if (xQueueReceive(s_nvs_queue, &job, portMAX_DELAY) == pdTRUE && job != nullptr) {
            job->ok = (job->fn != nullptr) ? (*job->fn)() : false;
            xSemaphoreGive(job->done);
        }
    }
}

bool ensure_nvs_worker()
{
    std::lock_guard<std::mutex> lock(s_nvs_worker_mu);
    if (s_nvs_task != nullptr) return true;
    if (s_nvs_queue == nullptr) {
        s_nvs_queue = xQueueCreate(4, sizeof(NvsJob *));
    }
    if (s_nvs_queue != nullptr && s_nvs_task == nullptr) {
        if (xTaskCreatePinnedToCoreWithCaps(
                nvs_worker_loop, "nvs_io", 2816, nullptr, 5, &s_nvs_task, 0,
                MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT) != pdPASS) {
            ESP_LOGW(TAG, "Could not spawn persistent nvs_io worker (free internal=%u)",
                     static_cast<unsigned>(heap_caps_get_free_size(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT)));
            s_nvs_task = nullptr;
        }
    }
    return s_nvs_task != nullptr;
}

bool run_on_internal_stack_impl(const std::function<bool()> &fn)
{
    int stack_probe = 0;
    if (esp_ptr_internal(&stack_probe)) {
        return fn();
    }

    if (ensure_nvs_worker()) {
        NvsJob job{};
        job.fn = &fn;
        // FreeRTOS places the queue control block in SRAM, even for PSRAM callers.
        job.done = xSemaphoreCreateBinary();
        if (!job.done) return false;
        NvsJob *ptr = &job;
        if (xQueueSend(s_nvs_queue, &ptr, pdMS_TO_TICKS(3000)) == pdTRUE) {
            // The worker borrows this job and the caller's captures until it signals completion.
            xSemaphoreTake(job.done, portMAX_DELAY);
        }
        vSemaphoreDelete(job.done);
        return job.ok;
    }

    // Under SRAM pressure, do not allocate a second task just to delete
    // the fallback worker. Its caller already waits for the operation.
    NvsJob job{&fn, xSemaphoreCreateBinary()};
    if (!job.done) return false;
    TaskHandle_t worker = nullptr;
    auto task_fn = [](void *arg) {
        auto *j = static_cast<NvsJob *>(arg);
        j->ok = (*j->fn)();
        xSemaphoreGive(j->done);
        vTaskSuspend(nullptr);
    };
    const BaseType_t created = xTaskCreatePinnedToCoreWithCaps(
        task_fn, "nvs_io_tmp", 2816, &job, 5, &worker, 0,
        MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
    if (created == pdPASS) {
        xSemaphoreTake(job.done, portMAX_DELAY);
        while (eTaskGetState(worker) != eSuspended) vTaskDelay(1);
        vTaskDeleteWithCaps(worker);
    } else {
        ESP_LOGE(TAG, "Failed to allocate internal-SRAM stack for nvs_io");
    }
    vSemaphoreDelete(job.done);
    return job.ok;
}

} // namespace

bool run_on_internal_stack(const std::function<bool()> &fn)
{
    return run_on_internal_stack_impl(fn);
}

void init()
{
    /* Pre-spawn the persistent internal-SRAM NVS worker during early boot while SRAM is plentiful! */
    ensure_nvs_worker();
    Config loaded;
    run_on_internal_stack([&loaded]() -> bool {
        esp_err_t err = nvs_flash_init();
        if (err != ESP_OK && err != ESP_ERR_NVS_NO_FREE_PAGES && err != ESP_ERR_NVS_NEW_VERSION_FOUND) {
            ESP_LOGW(TAG, "nvs_flash_init returned %s", esp_err_to_name(err));
        }

        nvs_handle_t h = 0;
        if (nvs_open(kNvsNamespace, NVS_READONLY, &h) == ESP_OK) {
            loaded.music_api_url = read_nvs_str(h, "m_url", loaded.music_api_url);
            loaded.music_api_key = read_nvs_str(h, "m_key", loaded.music_api_key);
            loaded.music_platform = read_nvs_str(h, "m_plat", loaded.music_platform);
            uint8_t app = 0;
            if (nvs_get_u8(h, "m_app", &app) == ESP_OK && app <= static_cast<uint8_t>(MusicApp::Netease)) {
                loaded.default_music_app = static_cast<MusicApp>(app);
            }
            uint8_t high_quality = 0;
            if (nvs_get_u8(h, "ne_hq", &high_quality) == ESP_OK) loaded.netease_high_quality = high_quality != 0;
            loaded.last_music_url = read_nvs_str(h, "m_last", "");
            loaded.caiyun_api_token = read_nvs_str(h, "cy_tok", loaded.caiyun_api_token);
            loaded.ota_channel = read_nvs_str(h, "ota_ch", loaded.ota_channel);
            loaded.ignored_ota_release = read_nvs_str(h, "ota_ignore", "");
            int32_t iv = 0;
            if (nvs_get_i32(h, "cam_q", &iv) == ESP_OK) loaded.cam_quality = iv;
            if (nvs_get_i32(h, "cam_fps", &iv) == ESP_OK) loaded.cam_stream_fps = iv;
            if (nvs_get_i32(h, "cam_ori", &iv) == ESP_OK) loaded.cam_orientation = iv;
            if (nvs_get_i32(h, "ui_thm", &iv) == ESP_OK) loaded.ui_theme = iv;
            if (nvs_get_i32(h, "wk_sens", &iv) == ESP_OK) loaded.wake_sensitivity = iv;
            if (nvs_get_i32(h, "scr_tmo", &iv) == ESP_OK) loaded.screen_timeout_sec = iv;
            loaded.wheel_title = read_nvs_str(h, "whl_tit", loaded.wheel_title);
            loaded.wheel_options = read_nvs_str(h, "whl_opt", loaded.wheel_options);
            uint8_t uv = 0;
            if (nvs_get_u8(h, "monitor_page", &uv) == ESP_OK) loaded.monitor_auto_open = uv != 0;
            if (nvs_get_u8(h, "monitor_allow", &uv) == ESP_OK) loaded.remote_monitor_allowed = uv != 0;
            if (nvs_get_u8(h, "cam_fs", &uv) == ESP_OK) loaded.cam_fullscreen = (uv != 0);
            if (nvs_get_u8(h, "cam_vsh", &uv) == ESP_OK) loaded.camera_voice_shutter = (uv != 0);
            if (nvs_get_u8(h, "mus_vwk", &uv) == ESP_OK) loaded.music_voice_wake = (uv != 0);
            if (nvs_get_u8(h, "shl_mwk", &uv) == ESP_OK) loaded.shell_music_wake = (uv != 0);
            if (nvs_get_u8(h, "spk_dsp", &uv) == ESP_OK) loaded.speaker_anti_clip = (uv != 0);
            if (nvs_get_u8(h, "st_led", &uv) == ESP_OK) loaded.status_led_enabled = (uv != 0);
            if (nvs_get_u8(h, "scr_chg", &uv) == ESP_OK) loaded.screen_on_charging = (uv != 0);
            if (nvs_get_u8(h, "web_cam", &uv) == ESP_OK) loaded.web_stream_enabled = (uv != 0);
            if (nvs_get_u8(h, "pwr_save", &uv) == ESP_OK) loaded.power_saver = uv != 0;
            if (nvs_get_u8(h, "cc_ring", &uv) == ESP_OK) loaded.cc_batt_ring = (uv != 0);
            if (nvs_get_u8(h, "bt_en", &uv) == ESP_OK) loaded.bt_enabled = (uv != 0);
            loaded.bt_name = read_nvs_str(h, "bt_name", loaded.bt_name);
            (void)nvs_get_u32(h, "wf_cnt", &loaded.woodfish_count);
            if (nvs_get_u8(h, "wf_mute", &uv) == ESP_OK) loaded.woodfish_muted = (uv != 0);
            (void)nvs_get_i32(h, "unbind_gen", &loaded.pending_unbind_generation);
            if (nvs_get_u8(h, "cld_gde", &uv) == ESP_OK) loaded.cloud_guide_seen = (uv != 0);
            nvs_get_u32(h, "cfg_rev", &loaded.revision);
            nvs_close(h);
        }
        return true;
    });

    sanitize(loaded);
    {
        std::lock_guard<std::mutex> lock(s_mu);
        s_cfg = loaded;
        s_loaded = true;
    }
    if (!ensure_cloud_secret()) ESP_LOGE(TAG, "Cloud credential unavailable, will retry");
    watch_game::init();
    apply_live_settings(loaded);
    ESP_LOGI(TAG, "loaded: dev_id=%s fw=v%s ota_ch=%s api_url=%s plat=%s custom_key=%s",
             permanent_device_id().c_str(), firmware_version().c_str(), loaded.ota_channel.c_str(),
             loaded.music_api_url.c_str(), loaded.music_platform.c_str(),
             loaded.music_api_key.empty() ? "no" : "yes");
}

bool ensure_cloud_secret()
{
    std::lock_guard<std::mutex> writer(s_write_mu);
    {
        std::lock_guard<std::mutex> lock(s_mu);
        if (s_cfg.cloud_secret.size() >= 16) return true;
    }
    char secret[65] = {};
    if (!run_on_internal_stack([&secret]() {
        nvs_handle_t h;
        if (nvs_open(kNvsNamespace, NVS_READWRITE, &h) != ESP_OK) return false;
        size_t size = sizeof(secret);
        esp_err_t err = nvs_get_str(h, "cld_sec", secret, &size);
        if (err == ESP_ERR_NVS_NOT_FOUND || (err == ESP_OK && size <= 16)) {
            uint8_t rnd[16];
            esp_fill_random(rnd, sizeof(rnd));
            for (size_t i = 0; i < sizeof(rnd); ++i) {
                snprintf(secret + i * 2, 3, "%02x", rnd[i]);
            }
            err = nvs_set_str(h, "cld_sec", secret);
        }
        if (err == ESP_OK) err = nvs_commit(h);
        nvs_close(h);
        return err == ESP_OK;
    })) return false;
    std::lock_guard<std::mutex> lock(s_mu);
    s_cfg.cloud_secret = secret;
    return true;
}

std::string permanent_device_id()
{
    // The S31 STA address is the six-byte factory base in this project.
    // Use the factory value even if a runtime STA override is introduced.
    uint8_t mac[6] = {};
    if (esp_read_mac(mac, ESP_MAC_EFUSE_FACTORY) != ESP_OK || (mac[0] & 1) ||
        std::all_of(mac, mac + 6, [](uint8_t b) { return b == 0; })) return {};
    char buf[24] = {};
    snprintf(buf, sizeof(buf), "VC-%02X%02X-%02X%02X-%02X%02X",
             mac[0], mac[1], mac[2], mac[3], mac[4], mac[5]);
    return buf;
}

std::string firmware_version()
{
    const esp_app_desc_t *desc = esp_app_get_description();
    if (desc && desc->version[0] != '\0') {
        return std::string(desc->version);
    }
    return "3.2.0";
}

Config get()
{
    std::lock_guard<std::mutex> lock(s_mu);
    return s_cfg;
}

bool power_saver() { return s_saver.load(); }

bool remote_monitor_allowed()
{
    std::lock_guard<std::mutex> lock(s_mu);
    return s_cfg.remote_monitor_allowed;
}

const char *music_app_label(MusicApp app)
{
    return app == MusicApp::Netease ? "网易云" : app == MusicApp::Music ? "音乐" : "未设置";
}

std::string sanitize_wheel_title(const std::string &raw)
{
    std::string s = trim_copy(raw);
    for (char &ch : s) {
        if (ch == '\r' || ch == '\n' || ch == '\t' || ch == '|') ch = ' ';
    }
    s = trim_copy(utf8_truncate(s, 24));
    return s.empty() ? std::string(kDefaultWheelTitle) : s;
}

std::string sanitize_wheel_options(const std::string &raw)
{
    std::vector<std::string> items;
    items.reserve(8);
    std::string cur;
    const size_t n = raw.size();
    auto flush = [&]() {
        std::string item = trim_copy(utf8_truncate(cur, 18));
        cur.clear();
        if (item.empty() || items.size() >= 8) return;
        items.push_back(std::move(item));
    };
    for (size_t i = 0; i < n;) {
        const unsigned char c = static_cast<unsigned char>(raw[i]);
        if (c == '|' || c == ',' || c == ';' || c == '\n' || c == '\r') {
            flush();
            ++i;
            continue;
        }
        /* Chinese comma '，'(EF BC 8C), ideographic comma '、'(E3 80 81), Chinese semicolon '；'(EF BC 9B) */
        if (i + 2 < n &&
            ((c == 0xEF && static_cast<unsigned char>(raw[i + 1]) == 0xBC &&
              (static_cast<unsigned char>(raw[i + 2]) == 0x8C || static_cast<unsigned char>(raw[i + 2]) == 0x9B)) ||
             (c == 0xE3 && static_cast<unsigned char>(raw[i + 1]) == 0x80 &&
              static_cast<unsigned char>(raw[i + 2]) == 0x81))) {
            flush();
            i += 3;
            continue;
        }
        if (c >= 0x20 || c >= 0x80) cur.push_back(static_cast<char>(c));
        ++i;
    }
    flush();
    if (items.size() < 2) return std::string(kDefaultWheelOptions);
    std::string out;
    for (size_t i = 0; i < items.size(); ++i) {
        if (i > 0) out.push_back('|');
        out += items[i];
    }
    return out;
}

std::string effective_music_api_key()
{
    std::lock_guard<std::mutex> lock(s_mu);
    return s_cfg.music_api_key;
}

bool has_music_api_key()
{
    return !effective_music_api_key().empty();
}

bool has_custom_music_api_key()
{
    return has_music_api_key();
}

std::string effective_caiyun_token()
{
    std::lock_guard<std::mutex> lock(s_mu);
    return s_cfg.caiyun_api_token;
}

bool has_caiyun_token()
{
    return !effective_caiyun_token().empty();
}

bool has_custom_caiyun_token()
{
    return has_caiyun_token();
}

bool update_and_save(const std::function<void(Config &)> &mutator)
{
    return update_and_save_at_revision(mutator, std::nullopt) == SaveResult::Saved;
}

SaveResult update_and_save_at_revision(const std::function<void(Config &)> &mutator,
                                       std::optional<uint32_t> expected_revision)
{
    std::lock_guard<std::mutex> write_lock(s_write_mu);
    Config candidate = get();
    if (expected_revision && *expected_revision != candidate.revision) {
        return SaveResult::Conflict;
    }
    if (mutator) mutator(candidate);
    sanitize(candidate);
    ++candidate.revision;
    if (s_loaded) {
        const char *task_name = pcTaskGetName(nullptr);
        if (!task_name || std::strcmp(task_name, "lvgl") != 0) {
            for (int wait = 0; wait < 24 && Display::get_instance().is_interaction_busy(); ++wait) {
                vTaskDelay(pdMS_TO_TICKS(15));
            }
        }
    }
    if (!run_on_internal_stack([&candidate]() { return write_to_nvs_on_internal_stack(candidate); })) {
        return SaveResult::Failed;
    }
    {
        std::lock_guard<std::mutex> lock(s_mu);
        s_cfg = candidate;
    }
    apply_live_settings(candidate);
    return SaveResult::Saved;
}

} // namespace watch_config
