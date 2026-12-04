#include "modules/cloud/intercom.hpp"

#include <algorithm>
#include <array>
#include "esp_aec.h"
#include <atomic>
#include <cstring>
#include <memory>
#include <mutex>
#include <new>

#include "cJSON.h"
#include "driver/jpeg_decode.h"
#include "esp_crt_bundle.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "esp_websocket_client.h"
#include "freertos/FreeRTOS.h"
#include "freertos/idf_additions.h"
#include "freertos/queue.h"
#include "freertos/task.h"
#include "lvgl.h"
#include "src/misc/cache/instance/lv_image_cache.h"

#include "brookesia/hal_adaptor/audio/device.hpp"
#include "brookesia/service_helper.hpp"
#include "modules/alarm/alarm_manager.hpp"
#include "modules/cloud/cloud_client.hpp"
#include "modules/config/watch_config.hpp"
#include "modules/display/display.hpp"
#include "modules/display/ui/ui_theme.hpp"
#include "modules/display/screens/common.hpp"
#include "modules/display/ui/ui_widgets.hpp"
#include "modules/general_services.hpp"
#include "modules/hw_jpeg.hpp"
#include "modules/media/music_session.hpp"

void ai_agents_refresh_bt_emote_banner();
bool ai_agents_conversation_active();
extern lv_font_t font_ui_14;
extern lv_font_t font_ui_28;
extern lv_font_t font_icons_28;
extern lv_font_t font_ui_20;

#ifdef VOCAT_INTERCOM_WEBSOCKET_PSRAM
namespace {
std::atomic<TaskHandle_t> websocket_worker{nullptr};
TaskFunction_t websocket_entry = nullptr;
void *websocket_arg = nullptr;

void run_websocket_worker(void *)
{
    for (;;) {
        ulTaskNotifyTake(pdTRUE, portMAX_DELAY);
        websocket_entry(websocket_arg);
    }
}
} // namespace

extern "C" BaseType_t vocat_is_intercom_websocket_task()
{
    return xTaskGetCurrentTaskHandle() == websocket_worker.load();
}

extern "C" BaseType_t vocat_start_intercom_websocket(TaskFunction_t entry, configSTACK_DEPTH_TYPE depth,
        void *arg, UBaseType_t priority, TaskHandle_t *task, BaseType_t core)
{
    // The intercom has one session owner and the component signals STOPPED before it returns.
    auto worker = websocket_worker.load();
    if (!worker) {
        if (xTaskCreatePinnedToCoreWithCaps(run_websocket_worker, "vocat_call_ws", depth,
                nullptr, priority, &worker, core, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT) != pdPASS) return pdFAIL;
        websocket_worker.store(worker);
    }
    *task = worker;
    websocket_entry = entry;
    websocket_arg = arg;
    xTaskNotifyGive(worker);
    return pdPASS;
}
#endif

namespace watch_intercom {
namespace {

using Agent = esp_brookesia::service::helper::AgentManager;
namespace hal = esp_brookesia::hal;
constexpr const char *kTag = "WatchIntercom";
constexpr size_t kSamples = 320;
constexpr int64_t kRingUs = 25'000'000;
constexpr int64_t kConnectUs = 8'000'000;
constexpr int64_t kPingUs = 3'000'000;
constexpr int64_t kHeartbeatUs = 10'000'000;
constexpr int kVideoWidth = 192;
constexpr int kVideoHeight = 144;
constexpr size_t kVideoPacketBytes = 24 * 1024;
using Frame = std::array<int16_t, kSamples>;

enum class Phase {Idle, Ringing, Connecting, Active, Ending};
enum class Mode {Voice, Video, Monitor};
enum class Speaker {None, Browser, Watch};
std::atomic<Phase> phase{Phase::Idle};
std::atomic<Mode> mode{Mode::Voice};
std::atomic<Speaker> speaker{Speaker::None};
std::atomic_bool duplex{false};
std::atomic_bool browser_mic{false};
std::atomic_bool monitor_fullscreen{false};
std::atomic_bool mic_selected{false};
std::atomic_bool mic_permitted{false};
std::atomic_bool overlay_active{false};
std::mutex token_mutex;
std::string current_token;
TaskHandle_t call_worker = nullptr;
lv_obj_t *overlay = nullptr;
lv_obj_t *status_label = nullptr;
lv_obj_t *accept_btn = nullptr;
lv_obj_t *caller_label = nullptr;
lv_obj_t *alarm_button = nullptr;
int64_t connected_since = 0;
lv_obj_t *mic_btn = nullptr;
lv_obj_t *end_label = nullptr;
lv_obj_t *video_image = nullptr;
lv_obj_t *video_placeholder = nullptr;
lv_image_dsc_t video_dsc{};

struct VideoSurface {
    uint8_t *packet = static_cast<uint8_t *>(heap_caps_aligned_alloc(16, kVideoPacketBytes, MALLOC_CAP_SPIRAM));
    uint16_t *front = static_cast<uint16_t *>(heap_caps_malloc(kVideoWidth * kVideoHeight * 2, MALLOC_CAP_SPIRAM));
    uint16_t *back = static_cast<uint16_t *>(heap_caps_malloc(kVideoWidth * kVideoHeight * 2, MALLOC_CAP_SPIRAM));
    uint8_t *pending = static_cast<uint8_t *>(heap_caps_aligned_alloc(16, kVideoPacketBytes, MALLOC_CAP_SPIRAM));
    std::mutex packet_mutex;
    size_t pending_size = 0;
    std::mutex mutex;
    bool fresh = false;

    ~VideoSurface()
    {
        heap_caps_free(pending);
        heap_caps_free(packet);
        heap_caps_free(front);
        heap_caps_free(back);
    }

    bool ready() const { return packet && pending && front && back; }
};

std::shared_ptr<VideoSurface> displayed_video;

struct Call {
    std::string token;
    Mode mode;
    DeclineCallback decline;
    std::shared_ptr<VideoSurface> video{};
    QueueHandle_t incoming = nullptr;
    hal::audio::CodecPlayerIface *player = nullptr;
    std::atomic_bool worker_stop{false};
    std::atomic_bool playback_done{false};
    std::atomic_bool video_done{false};
    std::atomic_uint received_audio{0};
    std::atomic_bool link_open{false};
    std::atomic_bool was_connected{false};
    int received_bytes = 0;
    uint8_t received_opcode = 0;
    alignas(int16_t) std::array<uint8_t, sizeof(Frame)> received{};
    std::atomic<int64_t> last_pong{0};
};

void update_video()
{
    if (!displayed_video || !video_image) return;
    std::unique_lock lock(displayed_video->mutex, std::try_to_lock);
    if (!lock || !displayed_video->fresh) return;
    displayed_video->fresh = false;
    std::swap(displayed_video->front, displayed_video->back);
    lv_image_cache_drop(&video_dsc);
    video_dsc = {};
    video_dsc.header.magic = LV_IMAGE_HEADER_MAGIC;
    video_dsc.header.cf = LV_COLOR_FORMAT_RGB565;
    video_dsc.header.w = kVideoWidth;
    video_dsc.header.h = kVideoHeight;
    video_dsc.header.stride = kVideoWidth * sizeof(uint16_t);
    video_dsc.data_size = kVideoWidth * kVideoHeight * sizeof(uint16_t);
    video_dsc.data = reinterpret_cast<const uint8_t *>(displayed_video->front);
    lv_image_set_src(video_image, &video_dsc);
    lv_obj_remove_flag(video_image, LV_OBJ_FLAG_HIDDEN);
    lv_obj_add_flag(video_placeholder, LV_OBJ_FLAG_HIDDEN);
    lv_obj_invalidate(video_image);
}

void render_overlay(lv_timer_t *timer)
{
    const auto state = phase.load();
    if (state == Phase::Idle || state == Phase::Ending) {
        lv_timer_delete(timer);
        lv_obj_delete(overlay);
        overlay = nullptr;
        if (displayed_video) {
            lv_image_cache_drop(&video_dsc);
            displayed_video.reset();
            video_image = video_placeholder = nullptr;
        }
        overlay_active.store(false);
        Display::get_instance().force_lvgl_overlay(false);
        return;
    }
    const bool ringing = state == Phase::Ringing;
    const bool active = state == Phase::Active;
    const bool monitor = mode.load() == Mode::Monitor;
    const auto who = speaker.load();
    const char *status = monitor ? (mic_selected.load() ? "监控对讲 · 麦克风开" : "监控对讲 · 麦克风关")
        : ringing ? "网页请求通话"
        : state == Phase::Connecting ? "正在接通"
        : duplex.load() ? (mic_selected.load() ? "双向通话中" : "本机麦克风关闭")
        : who == Speaker::Browser ? "对方正在讲话"
        : who == Speaker::Watch ? "麦克风已开启"
        : "麦克风已关闭";
    if (std::strcmp(lv_label_get_text(status_label), status) != 0) lv_label_set_text(status_label, status);
    if (active && !connected_since) connected_since = esp_timer_get_time();
    if (caller_label && active && connected_since) {
        char elapsed[20];
        const int seconds = (esp_timer_get_time() - connected_since) / 1000000;
        snprintf(elapsed, sizeof(elapsed), "%02d:%02d", seconds / 60, seconds % 60);
        if (std::strcmp(lv_label_get_text(caller_label), elapsed)) lv_label_set_text(caller_label, elapsed);
    }
    if (alarm_button) lv_obj_set_flag(alarm_button, LV_OBJ_FLAG_HIDDEN, !active || !watch_alarm::AlarmManager::get_instance().is_ringing());
    if (!monitor) lv_obj_align(lv_obj_get_parent(end_label), LV_ALIGN_CENTER, ringing ? -64 : 63, ringing ? 79 : 104);
    if (accept_btn) lv_obj_set_flag(accept_btn, LV_OBJ_FLAG_HIDDEN, !ringing);
    lv_obj_set_flag(mic_btn, LV_OBJ_FLAG_HIDDEN, !active);
    auto *mic_label = lv_obj_get_child(mic_btn, 0);
    const char *caption = monitor ? (mic_selected.load() ? "静音" : "开麦")
                                  : (mic_selected.load() ? "关闭麦克风" : "开启麦克风");
    if (std::strcmp(lv_label_get_text(mic_label), caption) != 0) lv_label_set_text(mic_label, caption);
    const char *end = monitor ? "结束" : ringing ? "拒绝" : "挂断";
    if (std::strcmp(lv_label_get_text(end_label), end) != 0) lv_label_set_text(end_label, end);
    if (!monitor && lv_obj_get_child(lv_layer_top(), -1) != overlay) lv_obj_move_foreground(overlay);
    if (video_image) {
        lv_obj_set_flag(video_placeholder, LV_OBJ_FLAG_HIDDEN, !active || !lv_obj_has_flag(video_image, LV_OBJ_FLAG_HIDDEN));
        if (active) update_video();
    }
}

bool show_overlay(const std::string &token, Mode presentation, const std::shared_ptr<VideoSurface> &surface)
{
    return Display::get_instance().send_display_task([token, presentation, surface]() {
        const bool monitor = presentation == Mode::Monitor;
        const bool video = presentation == Mode::Video;
        {
            std::lock_guard lock(token_mutex);
            if (phase.load() != (monitor ? Phase::Connecting : Phase::Ringing) ||
                    token != current_token || overlay) return;
        }
        lv_obj_t *top = lv_layer_top();
        if (!top) {
            phase.store(Phase::Ending);
            return;
        }
        const auto &theme = watch_ui::theme();
        overlay = lv_obj_create(top);
        lv_obj_remove_style_all(overlay);
        lv_obj_set_size(overlay, monitor ? 202 : LV_PCT(100), monitor ? 50 : LV_PCT(100));
        if (monitor) {
            watch_ui::apply_theme_card(overlay, true, 16);
            lv_obj_align(overlay, LV_ALIGN_TOP_MID, 0, 34);
        } else {
            lv_obj_add_flag(overlay, LV_OBJ_FLAG_CLICKABLE);
            watch_ui::apply_screen_bg(overlay);
        }
        lv_obj_remove_flag(overlay, LV_OBJ_FLAG_SCROLLABLE);

        auto label = [&](const char *text, const lv_font_t *font, int y) {
            auto *object = lv_label_create(overlay);
            lv_obj_set_style_text_font(object, font, 0);
            lv_obj_set_style_text_color(object, lv_color_hex(theme.text), 0);
            lv_label_set_text(object, text);
            lv_obj_align(object, LV_ALIGN_TOP_MID, 0, y);
            return object;
        };
        connected_since = 0;
        caller_label = label("设备主人", &font_ui_14, video ? 30 : 50);
        if (!monitor) label(video ? "视频通话" : "语音通话", &font_ui_28, video ? 49 : 78);
        status_label = label(monitor ? "监控对讲" : "网页请求通话", &font_ui_14, monitor ? 0 : video ? 86 : 119);
        accept_btn = monitor ? nullptr : watch_ui::create_solid_pill(overlay, "接听", theme.success, 0x041A0C, 104, 48);
        mic_btn = watch_ui::create_solid_pill(overlay, monitor ? "静音" : "关闭麦克风", theme.accent, theme.text,
                                             monitor ? 70 : 117, monitor ? 24 : 43);
        auto *end = watch_ui::create_solid_pill(overlay, monitor ? "结束" : "拒绝", theme.danger, 0xFFFFFF,
                                              monitor ? 70 : 103, monitor ? 24 : 43);
        end_label = lv_obj_get_child(end, 0);
        if (accept_btn) lv_obj_align(accept_btn, LV_ALIGN_CENTER, 64, 79);
        lv_obj_align(mic_btn, LV_ALIGN_CENTER, monitor ? -39 : -62, monitor ? 11 : 111);
        lv_obj_align(end, LV_ALIGN_CENTER, monitor ? 39 : -64, monitor ? 11 : 79);
        if (video) {
            displayed_video = surface;
            video_image = lv_image_create(overlay);
            lv_obj_align(video_image, LV_ALIGN_TOP_MID, 0, 116);
            lv_obj_add_flag(video_image, LV_OBJ_FLAG_HIDDEN);
            video_placeholder = label("等待对方画面", &font_ui_14, 174);
            lv_obj_add_flag(video_placeholder, LV_OBJ_FLAG_HIDDEN);
        }
        alarm_button = watch_ui::create_solid_pill(overlay, "关闭闹钟", theme.warn, theme.accent_fg, 126, 40);
        lv_obj_align(alarm_button, LV_ALIGN_CENTER, 0, 40);
        lv_obj_add_flag(alarm_button, LV_OBJ_FLAG_HIDDEN);
        lv_obj_add_event_cb(alarm_button, [](lv_event_t *) { watch_alarm::AlarmManager::get_instance().dismiss_ringing(); }, LV_EVENT_SHORT_CLICKED, nullptr);
        lv_obj_add_flag(mic_btn, LV_OBJ_FLAG_HIDDEN);
        lv_obj_add_flag(mic_btn, LV_OBJ_FLAG_CLICKABLE);
        lv_obj_add_flag(end, LV_OBJ_FLAG_CLICKABLE);
        if (accept_btn) {
            lv_obj_add_flag(accept_btn, LV_OBJ_FLAG_CLICKABLE);
            lv_obj_add_event_cb(accept_btn, [](lv_event_t *) {
                Phase expected = Phase::Ringing;
                if (phase.compare_exchange_strong(expected, Phase::Connecting)) mic_selected.store(true);
            }, LV_EVENT_SHORT_CLICKED, nullptr);
        }
        lv_obj_add_event_cb(mic_btn, [](lv_event_t *) {
            if (phase.load() == Phase::Active) {
                const bool next = !mic_selected.load();
                mic_selected.store(next);
                if (!next) mic_permitted.store(false);
            }
        }, LV_EVENT_SHORT_CLICKED, nullptr);
        lv_obj_add_event_cb(end, [](lv_event_t *) { cancel(); }, LV_EVENT_SHORT_CLICKED, nullptr);
        auto *timer = lv_timer_create(render_overlay, video ? 45 : 120, nullptr);
        if (!timer) {
            lv_obj_delete(overlay);
            overlay = nullptr;
            displayed_video.reset();
            video_image = video_placeholder = nullptr;
            overlay_active.store(false);
            phase.store(Phase::Ending);
            return;
        }
        Display::get_instance().force_lvgl_overlay(true);
        overlay_active.store(true);
    });
}

void websocket_event(void *arg, esp_event_base_t, int32_t event, void *opaque)
{
    auto &call = *static_cast<Call *>(arg);
    if (event == WEBSOCKET_EVENT_CONNECTED) {
        call.link_open.store(true);
        return;
    }
    if (event == WEBSOCKET_EVENT_DISCONNECTED || event == WEBSOCKET_EVENT_ERROR ||
            event == WEBSOCKET_EVENT_CLOSED) {
        phase.store(Phase::Ending);
        return;
    }
    if (event != WEBSOCKET_EVENT_DATA || phase.load() == Phase::Ending) return;
    const auto &data = *static_cast<esp_websocket_event_data_t *>(opaque);
    if (data.op_code >= 8) return;
    if (data.payload_offset == 0) {
        call.received_bytes = 0;
        call.received_opcode = data.op_code;
    }
    const bool video_packet = call.received_opcode == 2 && data.payload_len > static_cast<int>(sizeof(Frame)) && call.video;
    auto *packet = video_packet ? call.video->packet : call.received.data();
    const auto capacity = video_packet ? kVideoPacketBytes : call.received.size();
    if (data.payload_len <= 0 || data.payload_len > static_cast<int>(capacity) ||
            data.payload_offset < 0 ||
            data.data_len <= 0 || data.data_len > data.payload_len - data.payload_offset ||
            data.payload_offset != call.received_bytes || !data.fin) {
        phase.store(Phase::Ending);
        return;
    }
    std::memcpy(packet + data.payload_offset, data.data_ptr, data.data_len);
    call.received_bytes += data.data_len;
    if (call.received_bytes != data.payload_len) return;
    if (video_packet) {
        if (!connected() || std::memcmp(packet, "VCV1", 4) != 0) return;
        auto &surface = *call.video;
        std::unique_lock lock(surface.packet_mutex, std::try_to_lock);
        if (lock) {
            std::swap(surface.packet, surface.pending);
            surface.pending_size = call.received_bytes - 4;
        }
        return;
    }
    if (call.received_opcode == 2 && call.received_bytes == sizeof(Frame)) {
        if (!connected() || !(duplex.load() ? browser_mic.load() : speaker.load() == Speaker::Browser)) return;
        ++call.received_audio;
        Frame discarded;
        if (xQueueSend(call.incoming, call.received.data(), 0) != pdTRUE) {
            xQueueReceive(call.incoming, &discarded, 0);
            xQueueSend(call.incoming, call.received.data(), 0);
        }
        return;
    }
    if (call.received_opcode != 1) return;
    auto *json = cJSON_ParseWithLength(reinterpret_cast<const char *>(call.received.data()), call.received_bytes);
    if (!json) return;
    const char *kind = cJSON_GetStringValue(cJSON_GetObjectItemCaseSensitive(json, "type"));
    if (kind && std::strcmp(kind, "connected") == 0) {
        duplex.store(cJSON_IsTrue(cJSON_GetObjectItemCaseSensitive(json, "duplex")));
        Phase expected = Phase::Connecting;
        if (phase.compare_exchange_strong(expected, Phase::Active)) call.was_connected.store(true);
    } else if (kind && std::strcmp(kind, "media_state") == 0 && duplex.load()) {
        browser_mic.store(cJSON_IsTrue(cJSON_GetObjectItemCaseSensitive(json, "browser_mic")));
        mic_permitted.store(mic_selected.load() && cJSON_IsTrue(cJSON_GetObjectItemCaseSensitive(json, "watch_mic")));
    } else if (kind && std::strcmp(kind, "floor") == 0) {
        const char *who = cJSON_GetStringValue(cJSON_GetObjectItemCaseSensitive(json, "speaker"));
        const Speaker next = who && std::strcmp(who, "browser") == 0 ? Speaker::Browser
            : who && std::strcmp(who, "watch") == 0 ? Speaker::Watch : Speaker::None;
        if (speaker.exchange(next) != next) xQueueReset(call.incoming);
        const bool authorized = cJSON_IsTrue(cJSON_GetObjectItemCaseSensitive(json, "watch_mic"));
        mic_permitted.store(authorized && mic_selected.load());
    } else if (kind && std::strcmp(kind, "pong") == 0) {
        call.last_pong.store(esp_timer_get_time());
    } else if (kind && std::strcmp(kind, "ended") == 0) {
        phase.store(Phase::Ending);
    }
    cJSON_Delete(json);
}

bool send_text(esp_websocket_client_handle_t socket, const char *text)
{
    return esp_websocket_client_send_text(socket, text, std::strlen(text), pdMS_TO_TICKS(120)) >= 0;
}

// Keep JPEG decoding and PCM output off the network callback and microphone capture task.
void video_worker(void *arg)
{
    auto &call = *static_cast<Call *>(arg);
    auto &v = *call.video;
    while (!call.worker_stop.load()) {
        {
            std::lock_guard packet_lock(v.packet_mutex);
            if (v.pending_size) {
                auto *jpeg = v.pending + 4;
                jpeg_decode_picture_info_t info{};
                if (jpeg_decoder_get_info(jpeg, v.pending_size, &info) == ESP_OK &&
                    info.width == kVideoWidth && info.height == kVideoHeight) {
                    int width = 0, height = 0;
                    std::lock_guard lock(v.mutex);
                    v.fresh = hw_jpeg::decode_to_rgb565(jpeg, v.pending_size, v.back, kVideoWidth, kVideoHeight,
                                                         &width, &height) && width == kVideoWidth && height == kVideoHeight;
                }
                v.pending_size = 0;
            }
        }
        vTaskDelay(pdMS_TO_TICKS(10));
    }
    call.video_done.store(true);
    vTaskSuspend(nullptr);
}

void playback_worker(void *arg)
{
    auto &call = *static_cast<Call *>(arg);
    auto *player = call.player;
    auto *out = static_cast<int32_t *>(heap_caps_malloc(kSamples * 6 * sizeof(int32_t), MALLOC_CAP_SPIRAM));
    Frame frame{};
    int32_t last = 0;
    unsigned written = 0, muted = 0;
    if (!out || !player) phase.store(Phase::Ending);
    while (out && player && !call.worker_stop.load()) {
        if (xQueueReceive(call.incoming, &frame, pdMS_TO_TICKS(25)) != pdTRUE) continue;
        if (!connected() || !(duplex.load() ? browser_mic.load() : speaker.load() == Speaker::Browser)) continue;
        const auto &service = GeneralServices::get_instance();
        if (service.is_muted() || service.user_volume(60) == 0 || watch_alarm::AlarmManager::get_instance().is_ringing()) {
            ++muted;
            last = 0;
            continue;
        }
        size_t i = 0;
        int peak = 0;
        for (int16_t sample : frame) {
            peak = std::max(peak, std::abs(static_cast<int>(sample)));
            const int32_t target = static_cast<int32_t>(sample) * 65536;
            const auto step = (static_cast<int64_t>(target) - last) / 3;
            for (int n = 1; n <= 3; ++n) {
                out[i++] = static_cast<int32_t>(last + step * n);
                out[i++] = static_cast<int32_t>(last + step * n);
            }
            last = target;
        }
        // A music pause can silence the shared output after the floor state changes.
        player->set_playback_silenced(false);
        if (!player->write_data(reinterpret_cast<const uint8_t *>(out), i * sizeof(int32_t))) {
            phase.store(Phase::Ending);
            break;
        }
        if (++written == 1 || written % 250 == 0) {
            ESP_LOGI(kTag, "Downlink received=%u written=%u muted=%u peak=%d", call.received_audio.load(), written, muted, peak);
        }
    }
    ESP_LOGI(kTag, "Downlink end received=%u written=%u muted=%u", call.received_audio.load(), written, muted);
    heap_caps_free(out);
    call.playback_done.store(true);
    vTaskSuspend(nullptr);
}

struct VoiceCapture {
    aec_handle_t *aec = nullptr;
    int16_t *storage = nullptr;
    size_t chunk = 0, offset = 0;
    ~VoiceCapture() {
        if (aec) aec_destroy(aec);
        heap_caps_free(storage);
    }

    bool read(Frame &frame, bool cancel_echo) {
        auto &device = hal::AudioDevice::get_instance();
        if (!cancel_echo) return device.read_voice_pcm(frame.data(), frame.size());
        if (!aec) {
            aec_config_t config{};
            config.mic_num = config.ref_num = config.out_num = 1;
            config.filter_length = 4;
            config.sample_rate = 16000;
            config.caps = MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT;
            config.mode = AEC_MODE_FD_LOW_COST;
            config.nlp_level = AEC_NLP_LEVEL_NORMAL;
            aec = aec_create_from_config(&config);
            if (!aec) return false;
            int n = aec_get_chunksize(aec);
            if (n <= 0 || n > 2048) return false;
            chunk = n;
            if (chunk % 8) return false;
            storage = static_cast<int16_t *>(heap_caps_aligned_alloc(16, chunk * 3 * sizeof(int16_t), MALLOC_CAP_SPIRAM));
            offset = chunk;
        }
        if (!storage) return false;
        auto *ref = storage + chunk;
        auto *clean = ref + chunk;
        for (size_t pos = 0; pos < frame.size();) {
            if (offset == chunk) {
                for (size_t i = 0; i < chunk;) {
                    const auto n = std::min(kSamples, chunk - i);
                    if (!device.read_voice_pcm(storage + i, n, ref + i)) return false;
                    i += n;
                }
                aec_process(aec, storage, ref, clean);
                offset = 0;
            }
            const auto n = std::min(frame.size() - pos, chunk - offset);
            std::copy_n(clean + offset, n, frame.data() + pos);
            offset += n;
            pos += n;
        }
        return true;
    }
};

const char *run_media(Call &call)
{
    auto &music = media::MusicSession::get_instance();
    auto player = hal::acquire_first_interface<hal::audio::CodecPlayerIface>();
    if (!player) return "watch_audio_unavailable";
    auto initial_music = music.snapshot(true);
    const bool was_playing = initial_music.state == media::PlayStatus::Playing ||
                             initial_music.state == media::PlayStatus::Buffering;
    const bool monitor = call.mode == Mode::Monitor;
    const auto pause = was_playing && !monitor ? music.control("pause") : media::PlayCommandResult{};
    bool paused = pause.ok;
    auto restore_monitor_music = [&]() {
        if (!paused) return;
        const auto current = music.snapshot(true);
        const auto &before = initial_music.play_url.empty() ? initial_music.url : initial_music.play_url;
        const auto &after = current.play_url.empty() ? current.url : current.play_url;
        const bool same = initial_music.source == media::MusicSource::Bluetooth ?
            current.source == initial_music.source && current.bt_connected && initial_music.bt_peer == current.bt_peer && initial_music.title == current.title :
            !before.empty() && before == after;
        if (same && current.state == media::PlayStatus::Paused && !watch_alarm::AlarmManager::get_instance().is_ringing()) music.control("resume");
        paused = false;
    };
    bool resume_agent = false;
    bool audio_ready = monitor || !was_playing || paused;
    auto suspend_agent = [&]() {
        if (!Agent::is_running()) return true;
        const auto result = Agent::call_function_sync<bool>(Agent::FunctionId::GetSuspendStatus);
        if (result && !*result) {
            resume_agent = static_cast<bool>(Agent::call_function_sync(Agent::FunctionId::Suspend));
            return resume_agent;
        }
        return result && *result;
    };
    if (audio_ready && !monitor) audio_ready = suspend_agent();
    const bool player_open = audio_ready && player->open({32, 2, 48000});
    call.player = player.operator->();
    const char *failure = player_open ? "watch_media_connect" : "watch_audio_unavailable";
    bool recorder_ready = !monitor && audio_ready;
    bool speaking_before = false;
    if (phase.load() != Phase::Ending && player_open && !watch_alarm::AlarmManager::get_instance().is_ringing()) {
        TaskHandle_t playback_task = nullptr;
        TaskHandle_t video_task = nullptr;
        call.incoming = xQueueCreateWithCaps(3, sizeof(Frame), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
        const bool playback_started = call.incoming && xTaskCreatePinnedToCoreWithCaps(
            playback_worker, "call_out", 5120, &call, 6, &playback_task, 0, MALLOC_CAP_SPIRAM) == pdPASS;
        const bool video_started = call.video && xTaskCreatePinnedToCoreWithCaps(
            video_worker, "call_video", 8192, &call, 4, &video_task, 1, MALLOC_CAP_SPIRAM) == pdPASS;
        std::string path = "/ws/intercom/device/" + watch_config::permanent_device_id();
        esp_websocket_client_config_t config{};
        config.host = watch_cloud::kCloudHost;
        config.port = watch_cloud::kCloudPort;
        config.path = path.c_str();
        config.transport = WEBSOCKET_TRANSPORT_OVER_SSL;
        config.crt_bundle_attach = esp_crt_bundle_attach;
        config.disable_auto_reconnect = true;
        config.network_timeout_ms = 2000;
        config.task_name = "vocat_call_ws";
#ifdef VOCAT_INTERCOM_WEBSOCKET_PSRAM
        config.task_stack = 8 * 1024;
#else
        config.task_stack = 5 * 1024;
#endif
        config.task_prio = 6;
        config.buffer_size = 1024;
        auto socket = playback_started && (!call.video || video_started) ? esp_websocket_client_init(&config) : nullptr;
        if (!socket) failure = "watch_media_memory";
        if (socket) {
            esp_websocket_register_events(socket, WEBSOCKET_EVENT_ANY, websocket_event, &call);
            const auto socket_status = esp_websocket_client_start(socket);
            if (socket_status == ESP_OK) {
                const auto deadline = esp_timer_get_time() + kConnectUs;
                while (!call.link_open && phase.load() == Phase::Connecting && esp_timer_get_time() < deadline) {
                    vTaskDelay(pdMS_TO_TICKS(20));
                }
                if (call.link_open && phase.load() == Phase::Connecting && send_text(socket, call.token.c_str())) {
                    call.last_pong.store(esp_timer_get_time());
                    int64_t last_ping = 0;
                    bool last_mic = false;
                    VoiceCapture capture;
                    int read_failures = 0;
                    unsigned sent_frames = 0;
                    Frame frame{};

                    while (phase.load() == Phase::Connecting || phase.load() == Phase::Active) {
                        const auto now = esp_timer_get_time();
                        const bool live = connected();
                        if ((!live && now > deadline) || now - call.last_pong.load() > kHeartbeatUs) break;
                        if (now - last_ping >= kPingUs) {
                            if (!send_text(socket, R"({"type":"ping"})")) break;
                            last_ping = now;
                        }
                        if (watch_alarm::AlarmManager::get_instance().is_ringing()) {
                            xQueueReset(call.incoming);

                            vTaskDelay(pdMS_TO_TICKS(25));
                            continue;
                        }
                        const bool speaking = live && (duplex.load() ? browser_mic.load() : speaker.load() == Speaker::Browser);
                        if (monitor && speaking != speaking_before) {
                            if (speaking) {
                                initial_music = music.snapshot(true);
                                if (initial_music.state == media::PlayStatus::Playing || initial_music.state == media::PlayStatus::Buffering)
                                    paused = music.control("pause").ok;
                            } else {
                                restore_monitor_music();
                            }
                            speaking_before = speaking;
                        }
                        if (monitor && live && !recorder_ready && mic_selected.load() && !ai_agents_conversation_active())
                            recorder_ready = suspend_agent();
                        const bool mic = live && mic_selected.load() && recorder_ready;
                        if (mic != last_mic) {
                            if (!send_text(socket, mic ? R"({"type":"mic","enabled":true})"
                                                        : R"({"type":"mic","enabled":false})")) break;
                            last_mic = mic;
                        }
                        if (live && mic && mic_permitted.load() && (duplex.load() || speaker.load() == Speaker::Watch)) {
                            if (!capture.read(frame, duplex.load())) {
                                if (++read_failures >= 5) { ESP_LOGW(kTag, "Microphone capture unavailable"); break; }
                                vTaskDelay(pdMS_TO_TICKS(20));
                                continue;
                            }
                            read_failures = 0;
                            if (mic_selected.load() && mic_permitted.load() && (duplex.load() || speaker.load() == Speaker::Watch) && connected() &&
                                esp_websocket_client_send_bin(socket, reinterpret_cast<const char *>(frame.data()),
                                                             sizeof(frame), pdMS_TO_TICKS(80)) != sizeof(frame)) break;
                            if (++sent_frames % 250 == 0) ESP_LOGI(kTag, "Uplink frames=%u", sent_frames);
                        } else {
                            vTaskDelay(pdMS_TO_TICKS(10));
                        }
                    }
                }
                if (esp_websocket_client_is_connected(socket)) send_text(socket, R"({"type":"end"})");
                esp_websocket_client_stop(socket);
            } else {
                ESP_LOGW(kTag, "WebSocket start failed (%s), internal free=%u largest=%u",
                    esp_err_to_name(socket_status),
                    static_cast<unsigned>(heap_caps_get_free_size(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT)),
                    static_cast<unsigned>(heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT)));
            }
            esp_websocket_client_destroy(socket);
        }
        call.worker_stop.store(true);
        while ((playback_started && !call.playback_done.load()) || (video_started && !call.video_done.load())) vTaskDelay(1);
        if (playback_task) vTaskDeleteWithCaps(playback_task);
        if (video_task) vTaskDeleteWithCaps(video_task);
        if (call.incoming) vQueueDeleteWithCaps(call.incoming);
    }

    phase.store(Phase::Ending);
    mic_permitted.store(false);
    if (monitor) restore_monitor_music();
    const auto after = music.snapshot(true);
    if (player_open) {
        player->set_playback_silenced(after.state == media::PlayStatus::Paused);
        player->close();
    }
    if (resume_agent) {
        for (int attempt = 0; attempt < 3 && Agent::is_running(); ++attempt) {
            if (Agent::call_function_sync(Agent::FunctionId::Resume)) break;
            ESP_LOGW(kTag, "XiaoZhi audio restore failed (attempt %d)", attempt + 1);
            vTaskDelay(pdMS_TO_TICKS(100));
        }
    }
    const std::string intended_url = initial_music.play_url.empty() ? initial_music.url : initial_music.play_url;
    const std::string current_url = after.play_url.empty() ? after.url : after.play_url;
    if ((call.mode == Mode::Monitor || !call.was_connected.load()) && paused && after.state == media::PlayStatus::Paused &&
            !watch_alarm::AlarmManager::get_instance().is_ringing() &&
            ((initial_music.source == media::MusicSource::Bluetooth && after.source == initial_music.source &&
              after.bt_connected && initial_music.bt_peer == after.bt_peer && initial_music.title == after.title) ||
             (initial_music.source != media::MusicSource::Bluetooth && !intended_url.empty() && current_url == intended_url))) {
        music.control("resume");
    }
    return failure;
}

Call *pending_call = nullptr;

void call_task(void *)
{
    for (;;) {
        ulTaskNotifyTake(pdTRUE, portMAX_DELAY);
        std::unique_ptr<Call> call;
        {
            std::lock_guard lock(token_mutex);
            call.reset(pending_call);
            pending_call = nullptr;
        }
        if (!call) continue;
        const auto deadline = esp_timer_get_time() + kRingUs;
        while (phase.load() == Phase::Ringing && esp_timer_get_time() < deadline &&
                !watch_alarm::AlarmManager::get_instance().is_ringing()) {
            vTaskDelay(pdMS_TO_TICKS(50));
        }
        if (call->mode == Mode::Monitor && !watch_cloud::CloudClient::get_instance().viewing()) phase.store(Phase::Ending);
        if (phase.load() == Phase::Connecting) {
            ESP_LOGI(kTag, "Intercom accepted");
            const char *failure = run_media(*call);
            if (!call->was_connected.load()) {
                ESP_LOGW(kTag, "Intercom did not connect: %s", failure);
                call->decline(call->token, failure);
            }
        } else {
            call->decline(call->token, "watch_declined");
        }
        std::lock_guard lock(token_mutex);
        current_token.clear();
        speaker.store(Speaker::None);
        mic_selected.store(false);
        mic_permitted.store(false);
        phase.store(Phase::Idle);
        ESP_LOGI(kTag, "Intercom released");
    }
}

} // namespace

void invite(const std::string &token, bool video, bool monitor, const DeclineCallback &decline)
{
    if (token.size() != 48 || token.find_first_not_of("0123456789abcdef") != std::string::npos) return;
    std::lock_guard lock(token_mutex);
    if (busy() || overlay_active.load() || watch_alarm::AlarmManager::get_instance().is_ringing()) {
        decline(token, "watch_busy");
        return;
    }
    const Mode presentation = monitor ? Mode::Monitor : video ? Mode::Video : Mode::Voice;
    auto *call = new (std::nothrow) Call{token, presentation, decline};
    if (!call) {
        decline(token, "watch_media_memory");
        return;
    }
    if (video) {
        call->video = std::make_shared<VideoSurface>();
        if (!call->video->ready()) {
            delete call;
            decline(token, "watch_media_memory");
            return;
        }
    }
    current_token = token;
    duplex.store(false);
    browser_mic.store(false);
    mode.store(presentation);
    mic_selected.store(monitor);
    phase.store(monitor ? Phase::Connecting : Phase::Ringing);
    if ((!call_worker && xTaskCreatePinnedToCoreWithCaps(call_task, "intercom", 10240, nullptr, 6,
            &call_worker, 0, MALLOC_CAP_SPIRAM) != pdPASS) ||
            (presentation != Mode::Monitor && !show_overlay(token, presentation, call->video))) {
        current_token.clear();
        phase.store(Phase::Idle);
        decline(token, "watch_media_memory");
        delete call;
        return;
    }
    pending_call = call;
    xTaskNotifyGive(call_worker);
}

void cancel(const std::string &token)
{
    std::lock_guard lock(token_mutex);
    if (busy() && (token.empty() || token == current_token)) {
        mic_permitted.store(false);
        phase.store(Phase::Ending);
    }
}

bool busy()
{
    return phase.load() != Phase::Idle;
}

bool connected()
{
    return phase.load() == Phase::Active;
}

bool foreground_call()
{
    return busy() && mode.load() != Mode::Monitor;
}

bool video_call()
{
    return connected() && mode.load() == Mode::Video;
}

namespace {
lv_obj_t *view_page = nullptr;
lv_obj_t *view_status = nullptr;
lv_obj_t *view_live = nullptr;
lv_obj_t *view_live_dot = nullptr;
lv_obj_t *view_mic_status = nullptr;
lv_obj_t *talk_icon = nullptr;
lv_obj_t *view_stop = nullptr;
lv_obj_t *view_mic = nullptr;
lv_timer_t *view_timer = nullptr;
bool confirming = false;

void close_view_page()
{
    if (view_timer) lv_timer_delete(view_timer);
    view_timer = nullptr;
    if (view_page) lv_obj_delete(view_page);
    view_page = nullptr;
    monitor_fullscreen.store(false);
    if (!overlay_active.load()) Display::get_instance().force_lvgl_overlay(false);
    ai_agents_refresh_bt_emote_banner();
}
void refresh_view(lv_timer_t *)
{
    if (!watch_cloud::CloudClient::get_instance().viewing() || foreground_call()) {
        close_view_page();
        return;
    }
    const bool audio_connected = mode.load() == Mode::Monitor && connected();
    const bool show_secondary_action = confirming || audio_connected;
    const bool live = watch_cloud::CloudClient::get_instance().viewing_live();
    const char *phase = live ? "实时" : "连接中";
    if (std::strcmp(lv_label_get_text(view_live), phase)) lv_label_set_text(view_live, phase);
    lv_obj_set_flag(view_live_dot, LV_OBJ_FLAG_HIDDEN, !live);
    const char *text = confirming ? "结束远程查看？" : live ? "远程查看中" : "正在连接远程查看";
    if (std::strcmp(lv_label_get_text(view_status), text)) lv_label_set_text(view_status, text);
    lv_obj_set_flag(talk_icon, LV_OBJ_FLAG_HIDDEN, confirming || !monitor_talking());
    const char *audio = confirming ? "结束后将关闭摄像头与对讲" : !audio_connected ? "手表麦克风未接入" :
        monitor_mic_on() ? "手表麦克风已开" : "手表麦克风已关";
    if (std::strcmp(lv_label_get_text(view_mic_status), audio)) lv_label_set_text(view_mic_status, audio);
    auto *mic_label = lv_obj_get_child(view_mic, 0);
    const char *mic = confirming ? "继续查看" : monitor_mic_on() ? "关闭收音" : "开启收音";
    if (std::strcmp(lv_label_get_text(mic_label), mic)) lv_label_set_text(mic_label, mic);
    lv_obj_set_flag(view_mic, LV_OBJ_FLAG_HIDDEN, !show_secondary_action);
    const int16_t end_offset = show_secondary_action ? 57 : 0;
    if (lv_obj_get_style_x(view_stop, LV_PART_MAIN) != end_offset) {
        lv_obj_align(view_stop, LV_ALIGN_CENTER, end_offset, 78);
    }
    auto *label = lv_obj_get_child(view_stop, 0);
    const char *end = confirming ? "确认结束" : "结束查看";
    if (std::strcmp(lv_label_get_text(label), end)) lv_label_set_text(label, end);
    const auto &theme = watch_ui::theme();
    lv_obj_set_style_bg_color(view_stop, lv_color_hex(confirming ? theme.danger : theme.surface_hi), 0);
    lv_obj_set_style_text_color(label, lv_color_hex(confirming ? 0xffffff : theme.text), 0);
}
} // namespace

bool monitor_page_visible() { return monitor_fullscreen.load(); }
bool monitor_mic_on() { return mode.load() == Mode::Monitor && connected() && mic_selected.load(); }
bool monitor_talking() { return mode.load() == Mode::Monitor && connected() && (browser_mic.load() || speaker.load() == Speaker::Browser); }

void show_monitor_page(bool confirm_stop)
{
    Display::get_instance().send_display_task([confirm_stop]() {
        if (!watch_cloud::CloudClient::get_instance().viewing() || foreground_call()) return;
        confirming = confirm_stop;
        if (view_page) { refresh_view(nullptr); return; }
        auto &theme = watch_ui::theme();
        view_page = lv_obj_create(lv_layer_top());
        lv_obj_remove_style_all(view_page);
        lv_obj_set_size(view_page, LV_PCT(100), LV_PCT(100));
        watch_ui::apply_screen_bg(view_page);
        lv_obj_remove_flag(view_page, LV_OBJ_FLAG_SCROLLABLE);
        auto label = [](const char *s, const lv_font_t *font, int y, uint32_t color) {
            auto *obj = lv_label_create(view_page);
            lv_label_set_text(obj, s);
            lv_obj_set_style_text_font(obj, font, 0);
            lv_obj_set_style_text_color(obj, lv_color_hex(color), 0);
            lv_obj_align(obj, LV_ALIGN_CENTER, 0, y);
            return obj;
        };
        view_live = label("实时", &font_ui_14, -95, theme.text_sub);
        lv_obj_align(view_live, LV_ALIGN_CENTER, 6, -95);
        auto *dot = view_live_dot = lv_obj_create(view_page);
        lv_obj_remove_style_all(dot);
        lv_obj_set_size(dot, 8, 8);
        lv_obj_set_style_radius(dot, LV_RADIUS_CIRCLE, 0);
        lv_obj_set_style_bg_opa(dot, LV_OPA_COVER, 0);
        lv_obj_set_style_bg_color(dot, lv_color_hex(theme.danger), 0);
        lv_obj_align(dot, LV_ALIGN_CENTER, -17, -95);
        label(WI_CAMERA, &font_icons_28, -38, theme.accent);
        talk_icon = label("对讲", &font_ui_14, -38, theme.success);
        lv_obj_align(talk_icon, LV_ALIGN_CENTER, 43, -38);
        view_status = label("远程查看中", &font_ui_20, 0, theme.text);
        view_mic_status = label("", &font_ui_14, 30, theme.text_sub);
        view_mic = watch_ui::create_solid_pill(view_page, "关闭收音", theme.accent, theme.accent_fg, 102, 48);
        view_stop = watch_ui::create_solid_pill(view_page, "结束查看", theme.surface_hi, theme.text, 102, 48);
        lv_obj_align(view_mic, LV_ALIGN_CENTER, -57, 78);
        lv_obj_align(view_stop, LV_ALIGN_CENTER, 57, 78);
        lv_obj_add_event_cb(view_mic, [](lv_event_t *) {
            if (confirming) confirming = false;
            else if (connected()) {
                mic_selected.store(!mic_selected.load());
                if (!mic_selected.load()) mic_permitted.store(false);
            }
            refresh_view(nullptr);
        }, LV_EVENT_SHORT_CLICKED, nullptr);
        lv_obj_add_event_cb(view_stop, [](lv_event_t *) {
            if (confirming) watch_cloud::CloudClient::get_instance().end_viewing();
            confirming = true;
            refresh_view(nullptr);
        }, LV_EVENT_SHORT_CLICKED, nullptr);
        lv_obj_add_event_cb(view_page, [](lv_event_t *) {
            auto *indev = lv_indev_active();
            if (indev && lv_indev_get_gesture_dir(indev) == LV_DIR_RIGHT) {
                lv_indev_wait_release(indev);
                close_view_page();
            }
        }, LV_EVENT_GESTURE, nullptr);
        view_timer = lv_timer_create(refresh_view, 100, nullptr);
        monitor_fullscreen.store(true);
        Display::get_instance().force_lvgl_overlay(true);
        refresh_view(nullptr);
    });
}

void monitor_started()
{
    ai_agents_refresh_bt_emote_banner();
    if (watch_config::get().monitor_auto_open) show_monitor_page();
}

bool overlay_visible()
{
    if (monitor_fullscreen.load()) return true;
    const auto state = phase.load();
    return overlay_active.load() && state != Phase::Idle && state != Phase::Ending;
}

} // namespace watch_intercom
