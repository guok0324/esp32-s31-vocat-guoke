#include "modules/cloud/intercom.hpp"

#include <array>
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
#include "modules/display/ui/ui_widgets.hpp"
#include "modules/general_services.hpp"
#include "modules/hw_jpeg.hpp"
#include "modules/media/music_session.hpp"

extern lv_font_t font_ui_14;
extern lv_font_t font_ui_28;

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
std::atomic_bool mic_selected{false};
std::atomic_bool mic_permitted{false};
std::atomic_bool overlay_active{false};
std::mutex token_mutex;
std::string current_token;
lv_obj_t *overlay = nullptr;
lv_obj_t *status_label = nullptr;
lv_obj_t *accept_btn = nullptr;
lv_obj_t *mic_btn = nullptr;
lv_obj_t *end_label = nullptr;
lv_obj_t *video_image = nullptr;
lv_obj_t *video_placeholder = nullptr;
lv_image_dsc_t video_dsc{};

struct VideoSurface {
    uint8_t *packet = static_cast<uint8_t *>(heap_caps_aligned_alloc(16, kVideoPacketBytes, MALLOC_CAP_SPIRAM));
    uint16_t *front = static_cast<uint16_t *>(heap_caps_malloc(kVideoWidth * kVideoHeight * 2, MALLOC_CAP_SPIRAM));
    uint16_t *back = static_cast<uint16_t *>(heap_caps_malloc(kVideoWidth * kVideoHeight * 2, MALLOC_CAP_SPIRAM));
    std::mutex mutex;
    bool fresh = false;

    ~VideoSurface()
    {
        heap_caps_free(packet);
        heap_caps_free(front);
        heap_caps_free(back);
    }

    bool ready() const { return packet && front && back; }
};

std::shared_ptr<VideoSurface> displayed_video;

struct Call {
    std::string token;
    Mode mode;
    DeclineCallback decline;
    std::shared_ptr<VideoSurface> video{};
    QueueHandle_t incoming = nullptr;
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
        : who == Speaker::Browser ? "对方正在讲话"
        : who == Speaker::Watch ? "麦克风已开启"
        : "麦克风已关闭";
    if (std::strcmp(lv_label_get_text(status_label), status) != 0) lv_label_set_text(status_label, status);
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
        if (!monitor) label(video ? "视频通话" : "语音通话", &font_ui_28, video ? 40 : 65);
        status_label = label(monitor ? "监控对讲" : "网页请求通话", &font_ui_14, monitor ? 0 : video ? 86 : 119);
        accept_btn = monitor ? nullptr : watch_ui::create_solid_pill(overlay, "接听", theme.success, 0x041A0C, 164, 47);
        mic_btn = watch_ui::create_solid_pill(overlay, monitor ? "静音" : "关闭麦克风", theme.accent, theme.text,
                                             monitor ? 70 : 117, monitor ? 24 : 43);
        auto *end = watch_ui::create_solid_pill(overlay, monitor ? "结束" : "拒绝", theme.danger, 0xFFFFFF,
                                              monitor ? 70 : 103, monitor ? 24 : 43);
        end_label = lv_obj_get_child(end, 0);
        if (accept_btn) lv_obj_align(accept_btn, LV_ALIGN_CENTER, 0, 31);
        lv_obj_align(mic_btn, LV_ALIGN_CENTER, monitor ? -39 : -62, monitor ? 11 : 111);
        lv_obj_align(end, LV_ALIGN_CENTER, monitor ? 39 : 63, monitor ? 11 : 111);
        if (video) {
            displayed_video = surface;
            video_image = lv_image_create(overlay);
            lv_obj_align(video_image, LV_ALIGN_TOP_MID, 0, 116);
            lv_obj_add_flag(video_image, LV_OBJ_FLAG_HIDDEN);
            video_placeholder = label("等待对方画面", &font_ui_14, 174);
            lv_obj_add_flag(video_placeholder, LV_OBJ_FLAG_HIDDEN);
        }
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
        auto *jpeg = packet + 4;
        const auto size = static_cast<uint32_t>(call.received_bytes - 4);
        jpeg_decode_picture_info_t info{};
        if (jpeg_decoder_get_info(jpeg, size, &info) != ESP_OK ||
                info.width != kVideoWidth || info.height != kVideoHeight) return;
        auto &surface = *call.video;
        std::lock_guard lock(surface.mutex);
        int width = 0;
        int height = 0;
        surface.fresh = hw_jpeg::decode_to_rgb565(jpeg, size, surface.back, kVideoWidth, kVideoHeight, &width, &height)
                        && width == kVideoWidth && height == kVideoHeight;
        return;
    }
    if (call.received_opcode == 2 && call.received_bytes == sizeof(Frame)) {
        if (phase.load() != Phase::Active || speaker.load() != Speaker::Browser) return;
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
        Phase expected = Phase::Connecting;
        if (phase.compare_exchange_strong(expected, Phase::Active)) call.was_connected.store(true);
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

void run_media(Call &call)
{
    auto &music = media::MusicSession::get_instance();
    auto player = hal::acquire_first_interface<hal::audio::CodecPlayerIface>();
    if (!player || !player->open({32, 2, 48000})) return;
    const auto initial_music = music.snapshot(true);
    const bool was_playing = initial_music.state == media::PlayStatus::Playing ||
                             initial_music.state == media::PlayStatus::Buffering;
    const auto pause = was_playing ? music.control("pause") : media::PlayCommandResult{};
    const bool paused = was_playing && pause.ok;
    bool resume_agent = false;
    bool audio_ready = !was_playing || paused;
    if (audio_ready && Agent::is_running()) {
        const auto result = Agent::call_function_sync<bool>(Agent::FunctionId::GetSuspendStatus);
        if (result && !*result) {
            resume_agent = static_cast<bool>(Agent::call_function_sync(Agent::FunctionId::Suspend));
            audio_ready = resume_agent;
        }
    }
    if (phase.load() != Phase::Ending && audio_ready && !watch_alarm::AlarmManager::get_instance().is_ringing()) {
        call.incoming = xQueueCreateWithCaps(3, sizeof(Frame), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
        auto *output = static_cast<int32_t *>(heap_caps_malloc(kSamples * 6 * sizeof(int32_t), MALLOC_CAP_SPIRAM));
        std::string path = "/ws/intercom/device/" + watch_config::permanent_device_id();
        esp_websocket_client_config_t config{};
        config.host = watch_cloud::kCloudHost;
        config.port = watch_cloud::kCloudPort;
        config.path = path.c_str();
        config.transport = WEBSOCKET_TRANSPORT_OVER_SSL;
        config.crt_bundle_attach = esp_crt_bundle_attach;
        config.disable_auto_reconnect = true;
        config.network_timeout_ms = 2000;
        config.task_stack = 5 * 1024;
        config.task_prio = 6;
        config.buffer_size = 1024;
        auto socket = call.incoming && output ? esp_websocket_client_init(&config) : nullptr;
        if (socket) {
            esp_websocket_register_events(socket, WEBSOCKET_EVENT_ANY, websocket_event, &call);
            if (esp_websocket_client_start(socket) == ESP_OK) {
                const auto deadline = esp_timer_get_time() + kConnectUs;
                while (!call.link_open && phase.load() == Phase::Connecting && esp_timer_get_time() < deadline) {
                    vTaskDelay(pdMS_TO_TICKS(20));
                }
                if (call.link_open && phase.load() == Phase::Connecting && send_text(socket, call.token.c_str())) {
                    call.last_pong.store(esp_timer_get_time());
                    int64_t last_ping = 0;
                    bool last_mic = false;
                    bool speaker_enabled = false;
                    Frame frame{};
                    int32_t last_sample = 0;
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
                            speaker_enabled = false;
                            vTaskDelay(pdMS_TO_TICKS(25));
                            continue;
                        }
                        const bool mic = live && mic_selected.load();
                        if (mic != last_mic) {
                            if (!send_text(socket, mic ? R"({"type":"mic","enabled":true})"
                                                        : R"({"type":"mic","enabled":false})")) break;
                            last_mic = mic;
                        }
                        const bool downlink = live && speaker.load() == Speaker::Browser;
                        if (downlink != speaker_enabled) {
                            speaker_enabled = downlink;
                            player->set_playback_silenced(!downlink);
                            last_sample = 0;
                        }
                        if (downlink && xQueueReceive(call.incoming, &frame, pdMS_TO_TICKS(20)) == pdTRUE) {
                            if (speaker.load() != Speaker::Browser || !connected()) continue;
                            const auto &service = GeneralServices::get_instance();
                            if (service.is_muted() || service.user_volume(60) == 0) continue;
                            size_t i = 0;
                            for (int16_t sample : frame) {
                                const auto target = static_cast<int32_t>(sample) * 65536;
                                const auto step = (static_cast<int64_t>(target) - last_sample) / 3;
                                for (int n = 1; n <= 3; ++n) {
                                    const auto converted = static_cast<int32_t>(last_sample + step * n);
                                    output[i++] = converted;
                                    output[i++] = converted;
                                }
                                last_sample = target;
                            }
                            if (!player->write_data(reinterpret_cast<const uint8_t *>(output), i * sizeof(int32_t))) break;
                        } else if (live && speaker.load() == Speaker::Watch && mic && mic_permitted.load()) {
                            if (!hal::AudioDevice::get_instance().read_voice_pcm(frame.data(), frame.size())) break;
                            if (mic_selected.load() && mic_permitted.load() && speaker.load() == Speaker::Watch && connected() &&
                                    esp_websocket_client_send_bin(socket, reinterpret_cast<const char *>(frame.data()),
                                                                  sizeof(frame), pdMS_TO_TICKS(80)) != sizeof(frame)) break;
                        } else if (!downlink) {
                            vTaskDelay(pdMS_TO_TICKS(18));
                        }
                    }
                }
                if (esp_websocket_client_is_connected(socket)) send_text(socket, R"({"type":"end"})");
                esp_websocket_client_stop(socket);
            }
            esp_websocket_client_destroy(socket);
        }
        heap_caps_free(output);
        if (call.incoming) vQueueDeleteWithCaps(call.incoming);
    }

    phase.store(Phase::Ending);
    mic_permitted.store(false);
    const auto after = music.snapshot(true);
    player->set_playback_silenced(after.state == media::PlayStatus::Paused);
    player->close();
    if (resume_agent) Agent::call_function_sync(Agent::FunctionId::Resume);
    const std::string intended_url = initial_music.play_url.empty() ? initial_music.url : initial_music.play_url;
    const std::string current_url = after.play_url.empty() ? after.url : after.play_url;
    if ((call.mode == Mode::Monitor || !call.was_connected.load()) && paused && after.state == media::PlayStatus::Paused &&
            !watch_alarm::AlarmManager::get_instance().is_ringing() &&
            ((initial_music.source == media::MusicSource::Bluetooth && after.source == initial_music.source &&
              after.bt_connected && initial_music.bt_peer == after.bt_peer && initial_music.title == after.title) ||
             (initial_music.source != media::MusicSource::Bluetooth && !intended_url.empty() && current_url == intended_url))) {
        music.control("resume");
    }
}

void call_task(void *arg)
{
    {
        std::unique_ptr<Call> call(static_cast<Call *>(arg));
        const auto deadline = esp_timer_get_time() + kRingUs;
        while (phase.load() == Phase::Ringing && esp_timer_get_time() < deadline &&
                !watch_alarm::AlarmManager::get_instance().is_ringing()) {
            vTaskDelay(pdMS_TO_TICKS(50));
        }
        while (call->mode == Mode::Monitor && phase.load() == Phase::Connecting && !overlay_active.load() &&
                esp_timer_get_time() < deadline) vTaskDelay(pdMS_TO_TICKS(20));
        if (call->mode == Mode::Monitor && !overlay_active.load()) phase.store(Phase::Ending);
        if (phase.load() == Phase::Connecting) {
            ESP_LOGI(kTag, "Intercom accepted");
            run_media(*call);
            call->decline(call->token, "watch_busy");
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
    vTaskDeleteWithCaps(nullptr);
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
        decline(token, "watch_busy");
        return;
    }
    if (video) {
        call->video = std::make_shared<VideoSurface>();
        if (!call->video->ready()) {
            delete call;
            decline(token, "watch_busy");
            return;
        }
    }
    current_token = token;
    mode.store(presentation);
    mic_selected.store(monitor);
    phase.store(monitor ? Phase::Connecting : Phase::Ringing);
    if (!show_overlay(token, presentation, call->video) || xTaskCreatePinnedToCoreWithCaps(
            call_task, "intercom", 10240, call, 6, nullptr, 0, MALLOC_CAP_SPIRAM) != pdPASS) {
        current_token.clear();
        phase.store(Phase::Idle);
        decline(token, "watch_busy");
        delete call;
    }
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

bool overlay_visible()
{
    const auto state = phase.load();
    return overlay_active.load() && state != Phase::Idle && state != Phase::Ending;
}

} // namespace watch_intercom
