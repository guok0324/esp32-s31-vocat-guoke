#include "modules/audio/media_focus.hpp"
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
#if CONFIG_MBEDTLS_CHACHAPOLY_C
#include "mbedtls/ssl.h"
#include "mbedtls/ssl_ciphersuites.h"
#endif
#include "freertos/FreeRTOS.h"
#include "freertos/idf_additions.h"
#include "freertos/queue.h"
#include "freertos/task.h"
#include "lvgl.h"
#include "src/misc/cache/instance/lv_image_cache.h"

#include "brookesia/hal_adaptor/audio/device.hpp"
#include "brookesia/service_helper.hpp"
#include "modules/alarm/alarm_manager.hpp"
#include "modules/audio/voice_frontend.hpp"
#include "modules/cloud/cloud_client.hpp"
#include "modules/config/watch_config.hpp"
#include "modules/hardware/status_led.hpp"
#include "modules/display/display.hpp"
#include "modules/display/ui/ui_theme.hpp"
#include "modules/display/ui/media_decoder.hpp"
#include "modules/display/screens/common.hpp"
#include "modules/display/ui/ui_widgets.hpp"
#include "modules/general_services.hpp"
#include "modules/hw_jpeg.hpp"
#include "modules/media/music_session.hpp"

void ai_agents_refresh_bt_emote_banner();
bool ai_agents_conversation_active();
extern lv_font_t font_ui_14;
extern lv_font_t font_ui_28;
extern lv_font_t font_icons;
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
enum class CallEnd {None, Rejected, Local, Remote, Cancelled, Timeout, ConnectionLost, Failed};
enum class Mode {Voice, Video, Monitor};
enum class Speaker {None, Browser, Watch};
enum class MicState {Off, Opening, Busy, Unavailable, Ready};
std::atomic<Phase> phase{Phase::Idle};
std::atomic<CallEnd> call_end{CallEnd::None};
std::atomic<Mode> mode{Mode::Voice};
std::atomic<Speaker> speaker{Speaker::None};
std::atomic_bool duplex{false};
std::atomic_bool browser_mic{false};
std::atomic_bool monitor_fullscreen{false};
std::atomic_bool monitor_notice_visible{false};
std::atomic<uint32_t> monitor_noticed_epoch{0};
std::atomic_bool mic_selected{false};
std::atomic_bool mic_permitted{false};
std::atomic_uint mic_change{0};
std::atomic<MicState> mic_state{MicState::Off};
std::atomic_bool camera_toggle_supported{false};
std::atomic_bool camera_enabled{true};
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
int64_t end_feedback_until = 0;
lv_obj_t *mic_btn = nullptr;
lv_obj_t *mic_slash = nullptr;
lv_obj_t *camera_btn = nullptr;
lv_obj_t *camera_slash = nullptr;
lv_obj_t *hangup_btn = nullptr;
lv_obj_t *volume_btn = nullptr;
lv_obj_t *volume_slider = nullptr;
lv_obj_t *volume_value = nullptr;
int64_t volume_until = 0;
int64_t volume_sent = 0;
int volume_shown = -1;
bool four_controls = false;
lv_obj_t *reject_btn = nullptr;
lv_obj_t *answer_hint = nullptr;
lv_obj_t *reject_hint = nullptr;
lv_obj_t *call_icon = nullptr;
lv_obj_t *call_title = nullptr;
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
    AnswerCallback answer;
    uint32_t monitor_epoch = 0;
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
    std::atomic<int64_t> downlink_us{0};
    std::atomic<int64_t> audio_priority_until{0};
    watch_audio::CallReference *reference = nullptr;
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

void end_call(CallEnd reason)
{
    auto previous = CallEnd::None;
    call_end.compare_exchange_strong(previous, reason);
    mic_permitted.store(false);
    phase.store(Phase::Ending);
}

const char *end_feedback()
{
    switch (call_end.load()) {
    case CallEnd::Rejected: return "已拒接";
    case CallEnd::Local: return "已挂断";
    case CallEnd::Remote: return "对方已挂断";
    case CallEnd::Cancelled: return "对方已取消呼叫";
    case CallEnd::Timeout: return "来电未接听";
    case CallEnd::ConnectionLost: return "通话连接已断开";
    case CallEnd::Failed: return "通话未能接通";
    case CallEnd::None: return "通话已结束";
    }
    return "通话已结束";
}

void volume_text(int percent)
{
    if (volume_shown == percent) return;
    const bool icon_changed = volume_shown < 0 || (volume_shown == 0) != (percent == 0);
    volume_shown = percent;
    if (icon_changed) lv_label_set_text(lv_obj_get_child(volume_btn, 0), percent ? WI_SOUND : WI_MUTE);
    lv_label_set_text_fmt(volume_value, "%d%%", percent);
}

void call_volume_event(lv_event_t *event)
{
    if (phase.load() != Phase::Active) return;
    const auto code = lv_event_get_code(event);
    const auto now = esp_timer_get_time();
    const int value = lv_slider_get_value(volume_slider);
    volume_until = now + 2700000;
    volume_text(value);
    if (code == LV_EVENT_VALUE_CHANGED && now - volume_sent < 80000) return;
    volume_sent = now;
    GeneralServices::get_instance().set_user_volume(value);
}

void render_overlay(lv_timer_t *timer)
{
    const auto state = phase.load();
    if (state == Phase::Idle || state == Phase::Ending) {
        const auto now = esp_timer_get_time();
        if (!end_feedback_until) {
            for (auto *item : {accept_btn, reject_btn, answer_hint, reject_hint, mic_btn, camera_btn,
                               hangup_btn, volume_btn, volume_slider, status_label, caller_label, alarm_button, video_image, video_placeholder}) {
                if (item) lv_obj_add_flag(item, LV_OBJ_FLAG_HIDDEN);
            }
            lv_obj_remove_flag(call_icon, LV_OBJ_FLAG_HIDDEN);
            lv_label_set_text(call_title, end_feedback());
            lv_obj_set_style_text_font(call_title, &font_ui_20, 0);
            lv_obj_align(call_title, LV_ALIGN_CENTER, 0, 8);
            lv_obj_remove_flag(call_title, LV_OBJ_FLAG_HIDDEN);
            watch_ui::slide_in_y(call_title, 8, 120);
            end_feedback_until = now + 650000;
            return;
        }
        if (now < end_feedback_until) return;
        lv_timer_delete(timer);
        lv_obj_delete(overlay);
        overlay = nullptr;
        if (displayed_video) {
            lv_image_cache_drop(&video_dsc);
            displayed_video.reset();
            video_image = video_placeholder = nullptr;
        }
        overlay_active.store(false);
        if (!monitor_fullscreen.load() && !monitor_notice_visible.load()) {
            Display::get_instance().force_lvgl_overlay(false);
        }
        return;
    }
    const bool ringing = state == Phase::Ringing;
    const bool active = state == Phase::Active;
    const bool video = mode.load() == Mode::Video;
    const auto who = speaker.load();
    const bool alarm = active && watch_alarm::AlarmManager::get_instance().is_ringing();
    const char *status = state == Phase::Connecting ? "正在接通"
        : mic_state.load() == MicState::Unavailable && mic_selected.load() ? "麦克风暂不可用"
        : !duplex.load() && who == Speaker::Browser ? "对方正在讲话" : "";
    if (std::strcmp(lv_label_get_text(status_label), status) != 0) lv_label_set_text(status_label, status);
    const bool four = video && camera_toggle_supported.load();
    if (active && four_controls != four) {
        four_controls = four;
        lv_obj_set_x(volume_btn, four ? -89 : -68);
        lv_obj_set_x(hangup_btn, four ? 30 : 0);
        lv_obj_set_x(mic_btn, four ? 89 : 68);
    }
    if (active && !connected_since) {
        connected_since = esp_timer_get_time();
        lv_obj_set_style_text_font(caller_label, video ? &font_ui_14 : &font_ui_20, 0);
        lv_obj_align(caller_label, LV_ALIGN_TOP_MID, 0, video ? 43 : 175);
        if (!video) lv_obj_align(call_icon, LV_ALIGN_CENTER, 0, -46);
        watch_ui::slide_in_y(caller_label, 8, 120);
        watch_ui::slide_in_y(hangup_btn, 8, 120);
        watch_ui::slide_in_y(mic_btn, 8, 120);
        watch_ui::slide_in_y(volume_btn, 8, 120);
        if (camera_btn) watch_ui::slide_in_y(camera_btn, 8, 120);
    }
    if (active && connected_since) {
        char elapsed[20];
        const int seconds = (esp_timer_get_time() - connected_since) / 1000000;
        snprintf(elapsed, sizeof(elapsed), "%02d:%02d", seconds / 60, seconds % 60);
        if (std::strcmp(lv_label_get_text(caller_label), elapsed)) lv_label_set_text(caller_label, elapsed);
    }
    const bool dragging = lv_slider_is_dragged(volume_slider);
    const bool adjust = active && !alarm && (dragging || esp_timer_get_time() < volume_until);
    if (active && !dragging) {
        const int value = GeneralServices::get_instance().user_volume(60);
        if (value != volume_shown) {
            lv_slider_set_value(volume_slider, value, LV_ANIM_OFF);
            volume_text(value);
        }
    }
    lv_obj_set_flag(volume_slider, LV_OBJ_FLAG_HIDDEN, !adjust);
    lv_obj_set_flag(volume_btn, LV_OBJ_FLAG_HIDDEN, !active || alarm);
    lv_obj_set_flag(alarm_button, LV_OBJ_FLAG_HIDDEN, !alarm);
    lv_obj_set_flag(caller_label, LV_OBJ_FLAG_HIDDEN, !ringing && (!active || (video && (*status || alarm || adjust))));
    lv_obj_set_flag(accept_btn, LV_OBJ_FLAG_HIDDEN, !ringing);
    lv_obj_set_flag(reject_btn, LV_OBJ_FLAG_HIDDEN, !ringing);
    lv_obj_set_flag(answer_hint, LV_OBJ_FLAG_HIDDEN, !ringing);
    lv_obj_set_flag(reject_hint, LV_OBJ_FLAG_HIDDEN, !ringing);
    lv_obj_set_flag(hangup_btn, LV_OBJ_FLAG_HIDDEN, ringing);
    lv_obj_set_flag(call_icon, LV_OBJ_FLAG_HIDDEN, active && video);
    lv_obj_set_flag(call_title, LV_OBJ_FLAG_HIDDEN, !ringing);
    lv_obj_set_flag(status_label, LV_OBJ_FLAG_HIDDEN, !*status || (video && (alarm || adjust)));
    lv_obj_set_flag(mic_btn, LV_OBJ_FLAG_HIDDEN, !active);
    lv_obj_set_flag(mic_slash, LV_OBJ_FLAG_HIDDEN, mic_selected.load() && mic_state.load() == MicState::Ready);
    if (camera_btn) {
        lv_obj_set_flag(camera_btn, LV_OBJ_FLAG_HIDDEN, !active || !camera_toggle_supported.load());
        lv_obj_set_flag(camera_slash, LV_OBJ_FLAG_HIDDEN, camera_enabled.load());
    }
    if (lv_obj_get_child(lv_layer_top(), -1) != overlay) lv_obj_move_foreground(overlay);
    if (video_image) {
        lv_obj_set_flag(video_placeholder, LV_OBJ_FLAG_HIDDEN, !active || !lv_obj_has_flag(video_image, LV_OBJ_FLAG_HIDDEN));
        if (active) update_video();
    }
}

lv_obj_t *call_disc(lv_obj_t *parent, int x, int y, int diameter, uint32_t bg, const char *symbol,
                    const lv_font_t *font, lv_event_cb_t callback)
{
    auto *button = watch_ui::create_solid_icon_disc(parent, diameter, bg, 0xffffff, symbol, font);
    lv_obj_align(button, LV_ALIGN_CENTER, x - 180, y - 180);
    if (callback) {
        lv_obj_add_flag(button, LV_OBJ_FLAG_CLICKABLE);
        lv_obj_set_style_opa(button, LV_OPA_70, LV_STATE_PRESSED);
        lv_obj_add_event_cb(button, callback, LV_EVENT_SHORT_CLICKED, nullptr);
    }
    return button;
}

lv_obj_t *add_call_slash(lv_obj_t *button)
{
    static constexpr lv_point_precise_t points[] = {{1, 1}, {24, 24}};
    auto *slash = lv_line_create(button);
    lv_line_set_points(slash, points, 2);
    lv_obj_set_style_line_width(slash, 3, 0);
    lv_obj_set_style_line_color(slash, lv_color_hex(watch_ui::theme().danger), 0);
    lv_obj_set_style_line_rounded(slash, true, 0);
    lv_obj_center(slash);
    lv_obj_remove_flag(slash, LV_OBJ_FLAG_CLICKABLE);
    return slash;
}

// Horizontal receiver silhouette. Fixed coordinates avoid a rotated font layer.
void add_receiver(lv_obj_t *disc)
{
    static constexpr lv_point_precise_t arc[] = {{2,9},{3,6},{7,3},{12,2},{18,2},{23,3},{27,6},{28,9}};
    auto *line = lv_line_create(disc);
    lv_line_set_points(line, arc, 8);
    lv_obj_set_style_line_width(line, 5, 0);
    lv_obj_set_style_line_color(line, lv_color_white(), 0);
    lv_obj_set_style_line_rounded(line, true, 0);
    lv_obj_align(line, LV_ALIGN_CENTER, -1, -1);
    lv_obj_remove_flag(line, LV_OBJ_FLAG_CLICKABLE);
    for (int x : {-11, 11}) {
        auto *ear = lv_obj_create(disc);
        lv_obj_remove_style_all(ear);
        lv_obj_set_size(ear, 9, 9);
        lv_obj_align(ear, LV_ALIGN_CENTER, x, 4);
        lv_obj_set_style_radius(ear, 3, 0);
        lv_obj_set_style_bg_color(ear, lv_color_white(), 0);
        lv_obj_set_style_bg_opa(ear, LV_OPA_COVER, 0);
        lv_obj_remove_flag(ear, LV_OBJ_FLAG_CLICKABLE);
        lv_obj_remove_flag(ear, LV_OBJ_FLAG_SCROLLABLE);
    }
}

bool show_overlay(const std::string &token, Mode presentation, const std::shared_ptr<VideoSurface> &surface)
{
    return Display::get_instance().send_display_task([token, presentation, surface]() {
        const bool video = presentation == Mode::Video;
        {
            std::lock_guard lock(token_mutex);
            if (phase.load() != Phase::Ringing || token != current_token || overlay) return;
        }
        lv_obj_t *top = lv_layer_top();
        if (!top) {
            phase.store(Phase::Ending);
            return;
        }
        const auto &theme = watch_ui::theme();
        overlay = lv_obj_create(top);
        lv_obj_remove_style_all(overlay);
        lv_obj_set_size(overlay, LV_PCT(100), LV_PCT(100));
        lv_obj_add_flag(overlay, LV_OBJ_FLAG_CLICKABLE);
        watch_ui::apply_screen_bg(overlay);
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
        end_feedback_until = 0;
        if (video) {
            displayed_video = surface;
            video_image = lv_image_create(overlay);
            lv_obj_set_size(video_image, 248, 186);
            lv_image_set_inner_align(video_image, LV_IMAGE_ALIGN_CONTAIN);
            lv_obj_align(video_image, LV_ALIGN_TOP_MID, 0, 75);
            lv_obj_remove_flag(video_image, LV_OBJ_FLAG_CLICKABLE);
            lv_obj_add_flag(video_image, LV_OBJ_FLAG_HIDDEN);
            video_placeholder = label("等待对方画面", &font_ui_14, 174);
            lv_obj_add_flag(video_placeholder, LV_OBJ_FLAG_HIDDEN);
        } else video_image = video_placeholder = nullptr;
        call_icon = call_disc(overlay, 180, 92, 54, theme.surface_hi, video ? WI_VIDEO : LV_SYMBOL_CALL,
                             video ? &font_icons : LV_FONT_DEFAULT, nullptr);
        call_title = label(video ? "视频来电" : "语音来电", &font_ui_28, 137);
        caller_label = label("设备主人", &font_ui_20, 185);
        status_label = label("", &font_ui_14, video ? 43 : 224);
        reject_btn = call_disc(overlay, 128, 264, 56, 0xE73646, "", &font_icons_28, [](lv_event_t *) {
            if (phase.load() == Phase::Ringing) end_call(CallEnd::Rejected);
        });
        accept_btn = call_disc(overlay, 232, 264, 56, theme.success, WI_CHECK, &font_icons_28, [](lv_event_t *) {
            Phase expected = Phase::Ringing;
            if (phase.compare_exchange_strong(expected, Phase::Connecting)) mic_selected.store(true);
        });
        answer_hint = label("接听", &font_ui_14, 300);
        reject_hint = label("拒绝", &font_ui_14, 300);
        lv_obj_align(answer_hint, LV_ALIGN_TOP_MID, 52, 300);
        lv_obj_align(reject_hint, LV_ALIGN_TOP_MID, -52, 300);
        add_receiver(reject_btn);
        // The 248 x 186 picture ends at y=260. Keep every control below it.
        const bool four = four_controls = video && camera_toggle_supported.load();
        hangup_btn = call_disc(overlay, four ? 210 : 180, 300, 54, 0xE73646, "", &font_icons_28, [](lv_event_t *) {
            const auto state = phase.load();
            if (state == Phase::Connecting || state == Phase::Active) end_call(CallEnd::Local);
        });
        add_receiver(hangup_btn);
        volume_shown = -1;
        volume_until = volume_sent = 0;
        volume_btn = call_disc(overlay, four ? 91 : 112, 289, 44, theme.surface_hi, WI_SOUND, &font_icons, [](lv_event_t *) {
            if (phase.load() != Phase::Active) return;
            const auto now = esp_timer_get_time();
            volume_until = volume_until > now ? 0 : now + 3200000;
        });
        volume_slider = lv_slider_create(overlay);
        lv_obj_set_size(volume_slider, 168, 34);
        lv_obj_align(volume_slider, LV_ALIGN_TOP_MID, 0, 35);
        lv_slider_set_range(volume_slider, 0, 100);
        lv_obj_set_ext_click_area(volume_slider, 4);
        watch_ui::style_capsule_slider(volume_slider, 0x1966AF);
        lv_obj_set_style_bg_color(volume_slider, lv_color_hex(0x203348), LV_PART_MAIN);
        volume_value = lv_label_create(volume_slider);
        lv_obj_set_style_text_font(volume_value, &font_ui_14, 0);
        lv_obj_set_style_text_color(volume_value, lv_color_white(), 0);
        lv_obj_center(volume_value);
        lv_obj_remove_flag(volume_value, LV_OBJ_FLAG_CLICKABLE);
        for (auto event : {LV_EVENT_VALUE_CHANGED, LV_EVENT_RELEASED, LV_EVENT_PRESS_LOST})
            lv_obj_add_event_cb(volume_slider, call_volume_event, event, nullptr);
        lv_obj_add_flag(volume_btn, LV_OBJ_FLAG_HIDDEN);
        lv_obj_add_flag(volume_slider, LV_OBJ_FLAG_HIDDEN);
        mic_btn = call_disc(overlay, four ? 269 : 248, 289, 44, theme.surface_hi, "", &font_icons_28, [](lv_event_t *) {
            if (phase.load() != Phase::Active) return;
            const bool next = !mic_selected.load();
            mic_selected.store(next);
            if (!next) mic_permitted.store(false);
            mic_change.fetch_add(1);
        });
        auto *mic_head = lv_obj_create(mic_btn);
        lv_obj_remove_style_all(mic_head);
        lv_obj_set_size(mic_head, 9, 15);
        lv_obj_align(mic_head, LV_ALIGN_CENTER, 0, -4);
        lv_obj_set_style_radius(mic_head, 5, 0);
        lv_obj_set_style_bg_color(mic_head, lv_color_white(), 0);
        lv_obj_set_style_bg_opa(mic_head, LV_OPA_COVER, 0);
        lv_obj_remove_flag(mic_head, LV_OBJ_FLAG_SCROLLABLE);
        lv_obj_remove_flag(mic_head, LV_OBJ_FLAG_CLICKABLE);
        static constexpr lv_point_precise_t mic_base[] = {{0, 0}, {0, 4}, {4, 8}, {12, 8}, {16, 4}, {16, 0}};
        auto *base = lv_line_create(mic_btn);
        lv_line_set_points(base, mic_base, sizeof(mic_base) / sizeof(mic_base[0]));
        lv_obj_set_style_line_width(base, 2, 0);
        lv_obj_set_style_line_color(base, lv_color_white(), 0);
        lv_obj_align(base, LV_ALIGN_CENTER, 0, 6);
        lv_obj_remove_flag(base, LV_OBJ_FLAG_CLICKABLE);
        mic_slash = add_call_slash(mic_btn);
        camera_btn = video ? call_disc(overlay, 148, 300, 44, theme.surface_hi, WI_VIDEO, &font_icons, [](lv_event_t *) {
            if (phase.load() != Phase::Active || !camera_toggle_supported.load()) return;
            camera_enabled.store(!camera_enabled.load());
        }) : nullptr;
        camera_slash = camera_btn ? add_call_slash(camera_btn) : nullptr;
        alarm_button = watch_ui::create_solid_pill(overlay, "关闭闹钟", theme.warn, theme.accent_fg, 126, 40);
        lv_obj_align(alarm_button, LV_ALIGN_TOP_MID, 0, 26);
        lv_obj_add_flag(alarm_button, LV_OBJ_FLAG_HIDDEN);
        lv_obj_add_event_cb(alarm_button, [](lv_event_t *) { watch_alarm::AlarmManager::get_instance().dismiss_ringing(); }, LV_EVENT_SHORT_CLICKED, nullptr);
        lv_obj_add_flag(mic_btn, LV_OBJ_FLAG_HIDDEN);
        lv_obj_add_flag(hangup_btn, LV_OBJ_FLAG_HIDDEN);
        if (camera_btn) lv_obj_add_flag(camera_btn, LV_OBJ_FLAG_HIDDEN);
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
        watch_ui::slide_in_y(call_icon, 12, 130);
        watch_ui::slide_in_y(call_title, 12, 130);
        watch_ui::slide_in_y(reject_btn, 12, 130);
        watch_ui::slide_in_y(accept_btn, 12, 130);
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
        end_call(call.was_connected.load() ? CallEnd::ConnectionLost : CallEnd::Failed);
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
        // Under congestion sacrifice only incoming camera decode, never PCM.
        if (esp_timer_get_time() < call.audio_priority_until.load()) return;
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
            call.audio_priority_until.store(esp_timer_get_time() + 180000);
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
        camera_toggle_supported.store(cJSON_IsTrue(cJSON_GetObjectItemCaseSensitive(json, "camera_toggle")));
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
        const char *reason = cJSON_GetStringValue(cJSON_GetObjectItemCaseSensitive(json, "reason"));
        end_call(reason && std::strcmp(reason, "browser_hangup") == 0 ?
                 (call.was_connected.load() ? CallEnd::Remote : CallEnd::Cancelled) :
                 (call.was_connected.load() ? CallEnd::ConnectionLost : CallEnd::Failed));
    }
    cJSON_Delete(json);
}

bool send_text(esp_websocket_client_handle_t socket, const char *text)
{
    const auto len = static_cast<int>(std::strlen(text));
    return esp_websocket_client_send_text(socket, text, len, pdMS_TO_TICKS(120)) == len;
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
        if (xQueueReceive(call.incoming, &frame, pdMS_TO_TICKS(25)) != pdTRUE) {
            if (last != 0 && !watch_audio::playback_focus.alert()) {
                // Smoothly ramp down to zero on underrun so the speaker never pops
                size_t z = 0;
                for (int n = 1; n <= 96; ++n) {
                    const int32_t v = static_cast<int32_t>((static_cast<int64_t>(last) * (96 - n)) / 96);
                    out[z++] = v;
                    out[z++] = v;
                }
                last = 0;
                (void)player->write_data(reinterpret_cast<const uint8_t *>(out), z * sizeof(int32_t));
            }
            continue;
        }
        if (!connected() || !(duplex.load() ? browser_mic.load() : speaker.load() == Speaker::Browser)) continue;
        const auto &service = GeneralServices::get_instance();
        if (service.is_muted() || service.user_volume(60) == 0 || watch_audio::playback_focus.alert() || watch_alarm::AlarmManager::get_instance().is_ringing()) {
            ++muted;
            last = 0;
            continue;
        }
        size_t i = 0;
        int peak = 0;
        for (int16_t sample : frame) {
            peak = std::max(peak, std::abs(static_cast<int>(sample)));
            // Keep ~2.5 dB headroom (49152 vs 65536) so the compact enclosure speaker stays linear for AEC
            const int32_t target = static_cast<int32_t>(sample) * 49152;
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
        const auto accepted = esp_timer_get_time();
        if (call.reference && duplex.load()) call.reference->accepted(frame, accepted);
        if (peak > 220) call.downlink_us.store(accepted);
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
    watch_audio::VoiceFrontEnd fe;
    bool opened = false;

    bool open() {
        if (!opened) opened = fe.open();
        return opened;
    }

    void close() {
        fe.close();
        opened = false;
    }

    ~VoiceCapture() { close(); }

    bool read(Frame &frame, Call &call) {
        const auto last = call.downlink_us.load();
        const bool speaker_active = last && esp_timer_get_time() - last < 260000;
        watch_audio::VoiceFrontEnd::Options opt{};
        opt.reference = call.reference;
        opt.enable_aec = duplex.load() && call.reference;
        opt.enable_ns = true;
        opt.enable_agc = true;
        opt.ns_mode = 1;
        opt.target_duck = speaker_active ? 0.14f : 1.0f;
        opt.log_tag = kTag;
        return fe.read(frame, opt);
    }
};

void restore_agent(bool &pending)
{
    if (!pending) return;
    if (!Agent::is_running()) {
        pending = false;
        return;
    }
    const auto result = Agent::call_function_sync(Agent::FunctionId::Resume);
    const auto suspended = Agent::call_function_sync<bool>(Agent::FunctionId::GetSuspendStatus);
    if ((suspended && !*suspended) || (!suspended && suspended.error() == "No active agent")) {
        pending = false;
        ESP_LOGI(kTag, "XiaoZhi audio restored");
    } else {
        ESP_LOGW(kTag, "XiaoZhi audio restore pending: %s", result ? "still suspended" : result.error().c_str());
    }
}

esp_err_t intercom_tls_attach(void *conf)
{
    const esp_err_t err = esp_crt_bundle_attach(conf);
    if (err != ESP_OK) return err;
#if CONFIG_MBEDTLS_CHACHAPOLY_C
    /* Prefer ChaCha20-Poly1305 on the intercom media WSS too: faster than software AES on
       32-bit RISC-V and avoids hardware AES DMA internal-SRAM bounce allocations. */
    static const int suites[] = {
        MBEDTLS_TLS1_3_CHACHA20_POLY1305_SHA256,
        MBEDTLS_TLS_ECDHE_RSA_WITH_CHACHA20_POLY1305_SHA256,
        MBEDTLS_TLS_ECDHE_ECDSA_WITH_CHACHA20_POLY1305_SHA256,
        0,
    };
    mbedtls_ssl_conf_ciphersuites(static_cast<mbedtls_ssl_config *>(conf), suites);
#endif
    return ESP_OK;
}

const char *run_media(Call &call, bool &agent_restore_pending)
{
    auto &music = media::MusicSession::get_instance();
    auto player = hal::acquire_first_interface<hal::audio::CodecPlayerIface>();
    if (!player) return "watch_audio_unavailable";
    const bool monitor = call.mode == Mode::Monitor;
    const auto session_current = [&call]() {
        return !call.monitor_epoch || watch_cloud::CloudClient::get_instance().viewing_epoch() == call.monitor_epoch;
    };
    bool audio_ready = watch_audio::sync_focus();
    std::unique_lock voice_session(watch_audio::voice_session_mutex, std::defer_lock);
    VoiceCapture capture;
    auto prepare_capture = [&]() {
        if (!voice_session.owns_lock() && !voice_session.try_lock()) return false;
        if (!capture.open()) return false;
        if (!Agent::is_running()) return true;
        const auto result = Agent::call_function_sync<bool>(Agent::FunctionId::GetSuspendStatus);
        if (!result && result.error() == "No active agent") return true;
        if (result && !*result) {
            // A timed-out service call can still complete. Keep responsibility for restoring it.
            agent_restore_pending = true;
            const auto pause_result = Agent::call_function_sync(Agent::FunctionId::Suspend);
            const auto suspended = Agent::call_function_sync<bool>(Agent::FunctionId::GetSuspendStatus);
            if (!pause_result && (!suspended || !*suspended)) {
                ESP_LOGW(kTag, "XiaoZhi audio suspend failed: %s", pause_result.error().c_str());
            }
            return suspended && *suspended;
        }
        return result && *result;
    };
    bool recorder_ready = false;
    if (audio_ready && phase.load() != Phase::Ending && (!monitor || !ai_agents_conversation_active())) {
        // A foreground call ends an ongoing recording. Let the recording
        // worker return its microphone before attempting audio takeover.
        const auto until = esp_timer_get_time() + 1500000;
        while (!monitor && phase.load() == Phase::Connecting && !voice_session.try_lock() &&
               esp_timer_get_time() < until) vTaskDelay(pdMS_TO_TICKS(20));
        if (phase.load() != Phase::Ending && session_current()) recorder_ready = prepare_capture();
    }
    ESP_LOGI(kTag, "Audio takeover: recorder=%d, largest internal=%u, free PSRAM=%u", recorder_ready,
             static_cast<unsigned>(heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT)),
             static_cast<unsigned>(heap_caps_get_free_size(MALLOC_CAP_SPIRAM)));
    if (!monitor) audio_ready = audio_ready && recorder_ready;
    const bool player_open = audio_ready && phase.load() != Phase::Ending && session_current() &&
                             player->open({32, 2, 48000});
    call.player = player.operator->();
    const char *failure = player_open ? "watch_media_connect" : "watch_audio_unavailable";
    if (phase.load() != Phase::Ending && player_open && !watch_alarm::AlarmManager::get_instance().is_ringing()) {
        TaskHandle_t playback_task = nullptr;
        TaskHandle_t video_task = nullptr;
        // Keep FreeRTOS Queue_t + spinlock in internal SRAM (~150 B temporary during call).
        using Reference = watch_audio::CallReference;
        if (void *memory = heap_caps_malloc(sizeof(Reference), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT)) {
            call.reference = new (memory) Reference{};
        }
        call.incoming = xQueueCreate(3, sizeof(Frame));
        const bool playback_started = call.incoming && xTaskCreatePinnedToCoreWithCaps(
            playback_worker, "call_out", 5120, &call, 7, &playback_task, 0, MALLOC_CAP_SPIRAM) == pdPASS;
        const bool video_started = call.video && xTaskCreatePinnedToCoreWithCaps(
            video_worker, "call_video", 8192, &call, 5, &video_task, 1, MALLOC_CAP_SPIRAM) == pdPASS;
        std::string path = "/ws/intercom/device/" + watch_config::permanent_device_id();
        esp_websocket_client_config_t config{};
        config.host = watch_cloud::kCloudHost;
        config.port = watch_cloud::kCloudPort;
        config.path = path.c_str();
        config.transport = WEBSOCKET_TRANSPORT_OVER_SSL;
        config.crt_bundle_attach = intercom_tls_attach;
        config.disable_auto_reconnect = true;
        config.network_timeout_ms = 2000;
        config.task_name = "vocat_call_ws";
        config.task_core_id_set = true;
        config.task_core_id = 0;
#ifdef VOCAT_INTERCOM_WEBSOCKET_PSRAM
        config.task_stack = 8 * 1024;
#else
        config.task_stack = 5 * 1024;
#endif
        config.task_prio = 6;
        config.buffer_size = 2048;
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
                if (call.link_open && phase.load() == Phase::Connecting && session_current() && send_text(socket, call.token.c_str())) {
                    call.last_pong.store(esp_timer_get_time());
                    int64_t last_ping = 0;
                    MicState last_mic = MicState::Opening;
                    auto last_mic_change = mic_change.load();
                    int64_t next_capture_retry = 0;
                    int64_t next_agent_restore = 0;
                    bool last_camera = true;
                    int read_failures = 0;
                    unsigned sent_frames = 0;
                    Frame frame{};

                    while (phase.load() == Phase::Connecting || phase.load() == Phase::Active) {
                        if (!session_current()) {
                            end_call(CallEnd::Local);
                            break;
                        }
                        const auto now = esp_timer_get_time();
                        const bool live = connected();
                        if ((!live && now > deadline) || now - call.last_pong.load() > kHeartbeatUs) break;
                        if (now - last_ping >= kPingUs) {
                            if (!send_text(socket, R"({"type":"ping"})")) break;
                            last_ping = now;
                        }
                        if (live && call.video && camera_toggle_supported.load() && last_camera != camera_enabled.load()) {
                            last_camera = camera_enabled.load();
                            if (!last_camera) watch_cloud::CloudClient::get_instance().stop_call_camera();
                            if (!send_text(socket, last_camera ? R"({"type":"camera","enabled":true})"
                                                                : R"({"type":"camera","enabled":false})")) break;
                        }
                        if (watch_alarm::AlarmManager::get_instance().is_ringing()) {
                            xQueueReset(call.incoming);

                            vTaskDelay(pdMS_TO_TICKS(25));
                            continue;
                        }
                        const bool speaking = live && (duplex.load() ? browser_mic.load() : speaker.load() == Speaker::Browser);
                        const bool selected = live && mic_selected.load();
                        const bool agent_busy = monitor && !recorder_ready && ai_agents_conversation_active();
                        auto next_mic = selected ? (agent_busy ? MicState::Busy : MicState::Opening) : MicState::Off;
                        bool captured = false;
                        const auto capture_epoch = mic_change.load();
                        if (!selected || capture_epoch != last_mic_change) capture.fe.discard_pending();
                        if (!selected) {
                            read_failures = 0;
                            next_capture_retry = 0;
                            if (monitor && live && !speaking && voice_session.owns_lock() && (capture.opened || agent_restore_pending) &&
                                    now >= next_agent_restore) {
                                recorder_ready = false;
                                capture.close();
                                restore_agent(agent_restore_pending);
                                next_agent_restore = now + 1000000;
                            }
                        } else if (!agent_busy && now >= next_capture_retry) {
                            if (monitor && !recorder_ready) recorder_ready = prepare_capture();
                            if (recorder_ready && (duplex.load() || last_mic != MicState::Ready ||
                                                   speaker.load() != Speaker::Browser)) {
                                captured = capture.read(frame, call);
                            } else if (recorder_ready) {
                                // The half-duplex peer owns the floor; keep our previously verified state.
                                next_mic = MicState::Ready;
                            }
                            if (captured) {
                                read_failures = 0;
                                next_mic = MicState::Ready;
                            } else if (next_mic != MicState::Ready && (!recorder_ready || ++read_failures >= 5)) {
                                next_mic = MicState::Unavailable;
                                next_capture_retry = now + 1000000;
                                ESP_LOGW(kTag, "Microphone capture unavailable (ready=%d, monitor=%d)", recorder_ready, monitor);
                            } else if (last_mic == MicState::Ready) {
                                next_mic = MicState::Ready;
                            }
                        } else if (!agent_busy) {
                            next_mic = MicState::Unavailable;
                        }
                        if (!mic_selected.load()) next_mic = MicState::Off;
                        const auto selection_change = mic_change.load();
                        if (selection_change != capture_epoch) {
                            capture.fe.discard_pending();
                            continue;
                        }
                        if (next_mic != last_mic || selection_change != last_mic_change) {
                            const char *message = next_mic == MicState::Ready ? R"({"type":"mic","enabled":true})"
                                : next_mic == MicState::Busy ? R"({"type":"mic","enabled":false,"state":"busy"})"
                                : next_mic == MicState::Unavailable ? R"({"type":"mic","enabled":false,"state":"unavailable"})"
                                : next_mic == MicState::Opening ? R"({"type":"mic","enabled":false,"state":"opening"})"
                                : R"({"type":"mic","enabled":false,"state":"off"})";
                            if (!send_text(socket, message)) break;
                            mic_state.store(next_mic);
                            last_mic = next_mic;
                            last_mic_change = selection_change;
                        }
                        if (captured && next_mic == MicState::Ready && mic_selected.load() && mic_permitted.load() &&
                            (duplex.load() || speaker.load() == Speaker::Watch) && connected() && session_current()) {
                            const auto tx_start = esp_timer_get_time();
                            if (esp_websocket_client_send_bin(socket, reinterpret_cast<const char *>(frame.data()),
                                sizeof(frame), pdMS_TO_TICKS(80)) != sizeof(frame)) break;
                            if (esp_timer_get_time() - tx_start > 30000)
                                call.audio_priority_until.store(esp_timer_get_time() + 180000);
                            if (++sent_frames == 1 || sent_frames % 250 == 0) ESP_LOGI(kTag, "Uplink frames=%u", sent_frames);
                        } else vTaskDelay(pdMS_TO_TICKS(10));
                    }
                }
                if (call_end.load() == CallEnd::Local && esp_websocket_client_is_connected(socket)) {
                    send_text(socket, R"({"type":"end"})");
                }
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
        auto reap = [](TaskHandle_t task, const std::atomic_bool &done) {
            while (!done.load() || eTaskGetState(task) != eSuspended) vTaskDelay(1);
            vTaskDeleteWithCaps(task);
        };
        if (playback_started) reap(playback_task, call.playback_done);
        if (video_started) reap(video_task, call.video_done);
        if (call.reference) {
            call.reference->~Reference();
            heap_caps_free(call.reference);
            call.reference = nullptr;
        }
        if (call.incoming) vQueueDelete(call.incoming);
    }

    end_call(call.was_connected.load() ? CallEnd::ConnectionLost : CallEnd::Failed);
    if (call.video) watch_cloud::CloudClient::get_instance().stop_call_camera();
    const auto after = music.snapshot(true);
    if (player_open) {
        if (!watch_audio::playback_focus.alert()) player->set_playback_silenced(after.state == media::PlayStatus::Paused);
        player->close();
    }
    capture.close();
    if (voice_session.owns_lock()) {
        restore_agent(agent_restore_pending);
        voice_session.unlock();
    }
    return failure;
}

Call *pending_call = nullptr;

void call_task(void *)
{
    bool agent_restore_pending = false;
    for (;;) {
        if (!ulTaskNotifyTake(pdTRUE, agent_restore_pending ? pdMS_TO_TICKS(1000) : portMAX_DELAY)) {
            std::unique_lock voice_session(watch_audio::voice_session_mutex, std::try_to_lock);
            if (voice_session.owns_lock()) restore_agent(agent_restore_pending);
            continue;
        }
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
        if (call->mode == Mode::Monitor) {
            auto &client = watch_cloud::CloudClient::get_instance();
            const auto notice_deadline = esp_timer_get_time() + 2000000;
            while (phase.load() == Phase::Connecting && client.viewing_epoch() == call->monitor_epoch &&
                   !monitor_notice_shown(call->monitor_epoch) && esp_timer_get_time() < notice_deadline) {
                vTaskDelay(pdMS_TO_TICKS(20));
            }
            if (!client.monitoring_allowed() || client.viewing_epoch() != call->monitor_epoch ||
                !monitor_notice_shown(call->monitor_epoch)) end_call(CallEnd::Rejected);
        }
        if (phase.load() == Phase::Connecting) {
            if (call->mode != Mode::Monitor && call->answer) call->answer(call->token);
            ESP_LOGI(kTag, "Intercom accepted (mode=%d)", static_cast<int>(call->mode));
            const char *failure = run_media(*call, agent_restore_pending);
            if (!call->was_connected.load()) {
                ESP_LOGW(kTag, "Intercom did not connect: %s", failure);
                end_call(CallEnd::Failed);
                if (call_end.load() != CallEnd::Cancelled) {
                    call->decline(call->token, call_end.load() == CallEnd::Local ? "watch_hangup" : failure);
                }
            }
        } else {
            if (phase.load() == Phase::Ringing) end_call(CallEnd::Timeout);
            if (call_end.load() != CallEnd::Cancelled) {
                call->decline(call->token, call_end.load() == CallEnd::Timeout ? "unanswered" : "watch_declined");
            }
        }
        {
            std::lock_guard lock(token_mutex);
            current_token.clear();
            speaker.store(Speaker::None);
            mic_selected.store(false);
            mic_permitted.store(false);
            mic_state.store(MicState::Off);
            phase.store(Phase::Idle);
            watch_audio::set_owner(watch_audio::AudioOwner::Call, false);
            status_led::set(status_led::Source::Intercom, false);
        }
        // Includes declined, unanswered and failed calls. Never wait on an agent under token_mutex.
        media_decoder::restore_video_agent_if_idle();
        ESP_LOGI(kTag, "Intercom released");
    }
}

} // namespace

void invite(const std::string &token, bool video, uint32_t monitor_epoch, const DeclineCallback &decline,
            const AnswerCallback &answer)
{
    if (token.size() != 48 || token.find_first_not_of("0123456789abcdef") != std::string::npos) return;
    std::lock_guard lock(token_mutex);
    if (busy() || overlay_active.load() || watch_alarm::AlarmManager::get_instance().is_ringing()) {
        decline(token, "watch_busy");
        return;
    }
    const bool monitor = monitor_epoch != 0;
    if (monitor && (video || watch_cloud::CloudClient::get_instance().viewing_epoch() != monitor_epoch)) {
        decline(token, "watch_monitor_disabled");
        return;
    }
    const Mode presentation = monitor ? Mode::Monitor : video ? Mode::Video : Mode::Voice;
    auto *call = new (std::nothrow) Call{token, presentation, decline, answer, monitor_epoch};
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
    call_end.store(CallEnd::None);
    duplex.store(false);
    browser_mic.store(false);
    camera_toggle_supported.store(false);
    camera_enabled.store(true);
    mic_state.store(MicState::Opening);
    mode.store(presentation);
    mic_selected.store(monitor);
    phase.store(monitor ? Phase::Connecting : Phase::Ringing);
    status_led::set(status_led::Source::Intercom, true);
    /* Pin intercom capture worker to Core 1 with 16 KB PSRAM stack for PIE SIMD AEC + NS + AGC. */
    if ((!call_worker && xTaskCreatePinnedToCoreWithCaps(call_task, "intercom", 16384, nullptr, 6,
            &call_worker, 1, MALLOC_CAP_SPIRAM) != pdPASS) ||
            (presentation != Mode::Monitor && !show_overlay(token, presentation, call->video))) {
        current_token.clear();
        phase.store(Phase::Idle);
        status_led::set(status_led::Source::Intercom, false);
        decline(token, "watch_media_memory");
        delete call;
        return;
    }
    // Hold through ringing, setup, active audio and complete codec teardown.
    // The camera stream has its own lease and can outlive monitor talkback.
    watch_audio::set_owner(watch_audio::AudioOwner::Call, true);
    pending_call = call;
    xTaskNotifyGive(call_worker);
}

void cancel(const std::string &token)
{
    std::lock_guard lock(token_mutex);
    if (busy() && (token.empty() || token == current_token)) {
        end_call(token.empty() ? CallEnd::ConnectionLost : CallEnd::Cancelled);
    }
}

void cancel_monitor()
{
    std::lock_guard lock(token_mutex);
    if (busy() && mode.load() == Mode::Monitor) end_call(CallEnd::Local);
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
    return overlay_active.load() || (busy() && mode.load() != Mode::Monitor);
}

bool video_call()
{
    return connected() && mode.load() == Mode::Video;
}

bool video_camera_enabled()
{
    return video_call() && camera_enabled.load();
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
lv_obj_t *monitor_notice = nullptr;
lv_timer_t *monitor_notice_timer = nullptr;
uint32_t notice_epoch = 0;
bool confirming = false;

void close_monitor_notice()
{
    if (monitor_notice_timer) lv_timer_delete(monitor_notice_timer);
    monitor_notice_timer = nullptr;
    if (monitor_notice) lv_obj_delete(monitor_notice);
    monitor_notice = nullptr;
    monitor_notice_visible.store(false);
    if (!overlay_active.load() && !monitor_fullscreen.load()) Display::get_instance().force_lvgl_overlay(false);
}

void close_view_page()
{
    if (view_timer) lv_timer_delete(view_timer);
    view_timer = nullptr;
    if (view_page) lv_obj_delete(view_page);
    view_page = nullptr;
    monitor_fullscreen.store(false);
    if (!overlay_active.load() && !monitor_notice_visible.load()) Display::get_instance().force_lvgl_overlay(false);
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
    const char *text = confirming ? "结束远程监控？" : live ? "远程监控中" : "正在连接远程监控";
    if (std::strcmp(lv_label_get_text(view_status), text)) lv_label_set_text(view_status, text);
    lv_obj_set_flag(talk_icon, LV_OBJ_FLAG_HIDDEN, confirming || !monitor_talking());
    const auto current_mic = mic_state.load();
    const char *audio = confirming ? "结束后将关闭摄像头与对讲" : !audio_connected ? "仅查看画面" :
        !mic_selected.load() ? "设备麦克风已关闭" : current_mic == MicState::Ready ? "现场声音已开启" :
        current_mic == MicState::Busy ? "小智正在使用麦克风" : current_mic == MicState::Unavailable ?
        "设备麦克风暂不可用" : "正在接入现场声音";
    if (std::strcmp(lv_label_get_text(view_mic_status), audio)) lv_label_set_text(view_mic_status, audio);
    auto *mic_label = lv_obj_get_child(view_mic, 0);
    const char *mic = confirming ? "继续查看" : mic_selected.load() ? "关闭收音" : "开启收音";
    if (std::strcmp(lv_label_get_text(mic_label), mic)) lv_label_set_text(mic_label, mic);
    lv_obj_set_flag(view_mic, LV_OBJ_FLAG_HIDDEN, !show_secondary_action);
    lv_obj_align(view_mic, LV_ALIGN_CENTER, confirming ? -57 : 0, confirming ? 97 : 62);
    lv_obj_align(view_stop, LV_ALIGN_CENTER, confirming ? 57 : 0, 114 - (confirming ? 17 : 0));
    lv_obj_set_height(view_mic, confirming ? 48 : 42);
    lv_obj_set_height(view_stop, confirming ? 48 : 44);
    auto *label = lv_obj_get_child(view_stop, 0);
    const char *end = confirming ? "确认结束" : "结束查看";
    if (std::strcmp(lv_label_get_text(label), end)) lv_label_set_text(label, end);
    const auto &theme = watch_ui::theme();
    lv_obj_set_style_bg_color(view_stop, lv_color_hex(confirming ? theme.danger : theme.surface_hi), 0);
    lv_obj_set_style_text_color(label, lv_color_hex(confirming ? 0xffffff : theme.text), 0);
}
} // namespace

bool monitor_page_visible() { return monitor_fullscreen.load() || monitor_notice_visible.load(); }
bool monitor_mic_on() { return mode.load() == Mode::Monitor && connected() && mic_selected.load() && mic_state.load() == MicState::Ready; }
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
        view_status = label("远程监控中", &font_ui_20, 0, theme.text);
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
                mic_change.fetch_add(1);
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

bool monitor_started(uint32_t epoch)
{
    if (watch_config::get().monitor_auto_open) show_monitor_page();
    return Display::get_instance().send_display_task([epoch] {
        auto &client = watch_cloud::CloudClient::get_instance();
        if (client.viewing_epoch() != epoch) return;
        if (monitor_notice) close_monitor_notice();
        const auto &theme = watch_ui::theme();
        monitor_notice = lv_obj_create(lv_layer_top());
        lv_obj_remove_style_all(monitor_notice);
        lv_obj_set_size(monitor_notice, LV_PCT(100), LV_PCT(100));
        lv_obj_remove_flag(monitor_notice, LV_OBJ_FLAG_SCROLLABLE);
        lv_obj_remove_flag(monitor_notice, LV_OBJ_FLAG_GESTURE_BUBBLE);
        lv_obj_add_flag(monitor_notice, LV_OBJ_FLAG_CLICKABLE);
        auto *card = lv_obj_create(monitor_notice);
        lv_obj_remove_style_all(card);
        lv_obj_remove_flag(card, LV_OBJ_FLAG_SCROLLABLE);
        lv_obj_remove_flag(card, LV_OBJ_FLAG_GESTURE_BUBBLE);
        lv_obj_set_size(card, 254, 162);
        lv_obj_center(card);
        lv_obj_set_style_bg_color(card, lv_color_hex(theme.surface_hi), 0);
        lv_obj_set_style_bg_opa(card, LV_OPA_COVER, 0);
        lv_obj_set_style_radius(card, 28, 0);
        lv_obj_set_style_border_width(card, 2, 0);
        lv_obj_set_style_border_color(card, lv_color_hex(theme.accent), 0);
        auto *title = lv_label_create(card);
        lv_label_set_text(title, "设备正在\n远程监控中");
        lv_obj_set_style_text_align(title, LV_TEXT_ALIGN_CENTER, 0);
        lv_obj_set_style_text_font(title, &font_ui_20, 0);
        lv_obj_set_style_text_color(title, lv_color_hex(theme.text), 0);
        lv_obj_align(title, LV_ALIGN_TOP_MID, 0, 23);
        auto *accept = watch_ui::create_solid_pill(card, "知道了", theme.accent, theme.accent_fg, 102, 45);
        auto *pause = watch_ui::create_solid_pill(card, "暂停监控", theme.danger, 0xffffff, 102, 45);
        lv_obj_align(accept, LV_ALIGN_BOTTOM_MID, -56, -17);
        lv_obj_align(pause, LV_ALIGN_BOTTOM_MID, 56, -17);
        lv_obj_add_event_cb(accept, [](lv_event_t *) {
            monitor_noticed_epoch.store(notice_epoch);
            close_monitor_notice();
        }, LV_EVENT_SHORT_CLICKED, nullptr);
        lv_obj_add_event_cb(pause, [](lv_event_t *) {
            watch_cloud::CloudClient::get_instance().end_viewing("paused", notice_epoch);
            close_monitor_notice();
        }, LV_EVENT_SHORT_CLICKED, nullptr);
        watch_ui::slide_in_y(card, 10, 130);
        notice_epoch = epoch;
        monitor_notice_visible.store(true);
        Display::get_instance().force_lvgl_overlay(true);
        monitor_notice_timer = lv_timer_create([](lv_timer_t *) {
            if (watch_cloud::CloudClient::get_instance().viewing_epoch() != notice_epoch) close_monitor_notice();
            else monitor_noticed_epoch.store(notice_epoch);
        }, 100, nullptr);
        ai_agents_refresh_bt_emote_banner();
    });
}

bool monitor_notice_shown(uint32_t epoch)
{
    return epoch != 0 && monitor_noticed_epoch.load() == epoch;
}

bool overlay_visible()
{
    if (monitor_fullscreen.load() || monitor_notice_visible.load()) return true;
    return overlay_active.load();
}

} // namespace watch_intercom
